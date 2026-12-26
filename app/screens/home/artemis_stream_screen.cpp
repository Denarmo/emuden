// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Full-screen live PC streaming screen (route "artemis_stream"):
// Renders decoded NV12/I420 video frames via GPU YUV->RGB shader, routes touch via
// TouchInputRouter (defaulting to Trackpad Natural), forwards gamepad input, shows an
// optional Performance HUD, and provides a translucent overlay menu to switch touch modes
// or disconnect cleanly via /cancel (restoring Apollo's physical monitors).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/glyphs.h"
#include "den/app/pages.h"
#include "den/app/player_view.h"
#include "den/app/registry.h"
#include "den/base/log.h"
#include "den/gfx/canvas.h"
#include "den/gfx/device.h"
#include "den/gfx/gl.h"
#include "den/platform/lifecycle.h"
#include "den/platform/media_decode.h"
#include "den/platform/pal.h"
#include "den/platform/refresh.h"
#include "den/platform/text_input.h"
#include "den/streaming/moonlight_protocol.h"
#include "den/streaming/stream_session.h"
#include "den/streaming/types.h"
#include "den/ui/glyphs.h"
#include "stream_hud.h"
#include "stream_ime.h"

#if defined(__ANDROID__)
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/hardware_buffer.h>
#include <unistd.h>
#endif

namespace den::app {

namespace artemis {
std::filesystem::path StreamingDir();
streaming::ClientCapabilities LocalClientCaps();
streaming::StreamSettings ReadConsoleStreamSettings();
streaming::StreamSettings ReadConsoleStreamSettingsForHost(const std::string& host_id);
std::optional<streaming::HostProfile> FindPairedHost(const std::string& host_id);
} // namespace artemis

namespace {

constexpr float MENU_CORNER = 64.0f;
constexpr float MENU_ROW_HEIGHT = 48.0f;
constexpr gl::Enum GL_RG8_FMT = 0x822Bu;
constexpr gl::Enum GL_RG_FMT = 0x8227u;
#if defined(__ANDROID__)
constexpr gl::Enum GL_TEXTURE_EXTERNAL_OES_ENUM = 0x8D65u;

struct AndroidEglVideoCalls {
    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC GetNativeClientBuffer = nullptr;
    PFNEGLCREATEIMAGEKHRPROC CreateImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC DestroyImage = nullptr;
    PFNEGLCREATESYNCKHRPROC CreateSync = nullptr;
    PFNEGLDESTROYSYNCKHRPROC DestroySync = nullptr;
    PFNEGLWAITSYNCKHRPROC WaitSync = nullptr;
    void (*ImageTargetTexture2D)(gl::Enum, void*) = nullptr;
    bool loaded = false;
    bool available = false;

    bool EnsureLoaded() {
        if (loaded) {
            return available;
        }
        loaded = true;
        const auto get = [](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(eglGetProcAddress(name));
            return fn != nullptr;
        };
        available = get(GetNativeClientBuffer, "eglGetNativeClientBufferANDROID") &&
                    get(CreateImage, "eglCreateImageKHR") &&
                    get(DestroyImage, "eglDestroyImageKHR") &&
                    get(ImageTargetTexture2D, "glEGLImageTargetTexture2DOES");
        get(CreateSync, "eglCreateSyncKHR");
        get(DestroySync, "eglDestroySyncKHR");
        get(WaitSync, "eglWaitSyncKHR");
        return available;
    }
};

gl::UInt CompileExternalOesProgram() {
    static constexpr const char* kVsSrc =
        "#version 300 es\n"
        "precision highp float;\n"
        "in vec2 a_pos;\n"
        "in vec2 a_uv;\n"
        "uniform vec2 u_view;\n"
        "out vec2 v_uv;\n"
        "void main() {\n"
        "    v_uv = a_uv;\n"
        "    gl_Position = vec4(a_pos.x / u_view.x * 2.0 - 1.0, 1.0 - a_pos.y / u_view.y * 2.0, 0.0, 1.0);\n"
        "}\n";
    static constexpr const char* kFsSrc =
        "#version 300 es\n"
        "#extension GL_OES_EGL_image_external_essl3 : require\n"
        "precision highp float;\n"
        "in vec2 v_uv;\n"
        "uniform samplerExternalOES u_tex_ext;\n"
        "out vec4 o_color;\n"
        "void main() {\n"
        "    o_color = vec4(texture(u_tex_ext, v_uv).rgb, 1.0);\n"
        "}\n";
    auto compile = [](gl::Enum type, const char* src) -> gl::UInt {
        const gl::UInt sh = gl::CreateShader(type);
        gl::ShaderSource(sh, 1, &src, nullptr);
        gl::CompileShader(sh);
        gl::Int ok = 0;
        gl::GetShaderiv(sh, gl::COMPILE_STATUS, &ok);
        if (!ok) {
            gl::DeleteShader(sh);
            return 0;
        }
        return sh;
    };
    const gl::UInt vs = compile(gl::VERTEX_SHADER, kVsSrc);
    const gl::UInt fs = compile(gl::FRAGMENT_SHADER, kFsSrc);
    if (!vs || !fs) {
        if (vs) gl::DeleteShader(vs);
        if (fs) gl::DeleteShader(fs);
        return 0;
    }
    const gl::UInt prog = gl::CreateProgram();
    gl::AttachShader(prog, vs);
    gl::AttachShader(prog, fs);
    gl::BindAttribLocation(prog, 0, "a_pos");
    gl::BindAttribLocation(prog, 1, "a_uv");
    gl::LinkProgram(prog);
    gl::DeleteShader(vs);
    gl::DeleteShader(fs);
    gl::Int ok = 0;
    gl::GetProgramiv(prog, gl::LINK_STATUS, &ok);
    if (!ok) {
        gl::DeleteProgram(prog);
        return 0;
    }
    return prog;
}
#endif

constexpr const char* kRgbaFragmentShader = R"(
in vec2 v_uv;
uniform sampler2D u_tex_rgba;
out vec4 o_color;
void main() {
    o_color = vec4(texture(u_tex_rgba, v_uv).rgb, 1.0);
}
)";

constexpr const char* kYuvVertexShader = R"(
in vec2 a_pos;
in vec2 a_uv;
uniform vec2 u_view;
out vec2 v_uv;
void main() {
    v_uv = a_uv;
    gl_Position = vec4(a_pos.x / u_view.x * 2.0 - 1.0, 1.0 - a_pos.y / u_view.y * 2.0, 0.0, 1.0);
}
)";

constexpr const char* kYuvFragmentShader = R"(
in vec2 v_uv;
uniform sampler2D u_tex_y;
uniform sampler2D u_tex_uv;
uniform sampler2D u_tex_u;
uniform sampler2D u_tex_v;
uniform int u_is_nv12;
out vec4 o_color;
void main() {
    float y = texture(u_tex_y, v_uv).r;
    vec2 uv;
    if (u_is_nv12 != 0) {
        uv = texture(u_tex_uv, v_uv).rg - vec2(0.501961);
    } else {
        uv = vec2(texture(u_tex_u, v_uv).r, texture(u_tex_v, v_uv).r) - vec2(0.501961);
    }
    // BT.709 full-range (0..255), matching BuildArtemisSdp color_range=1 and emuden-host.
    float r = y + 1.574800 * uv.y;
    float g = y - 0.187324 * uv.x - 0.468124 * uv.y;
    float b = y + 1.855600 * uv.x;
    o_color = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);
}
)";

constexpr const char* kFullscreenNdcVs = R"(
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
void main() {
    v_uv = a_uv;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

// AMD FidelityFX FSR 1.0 EASU (12-tap edge-adaptive directional Lanczos2 with deringing clamp).
constexpr const char* kFsr1EasuFs = R"(
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_src_size;
uniform vec2 u_inv_src_size;
out vec4 o_color;

float FsrLuma(vec3 c) {
    return 0.5 * c.g + 0.25 * (c.r + c.b);
}

void FsrEasuSet(inout vec2 dir, inout float len, vec2 pp, bool biS, bool biT, bool biU, bool biV,
                float lA, float lB, float lC, float lD, float lE) {
    float w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w = pp.x * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = lenX > 1e-5 ? (1.0 / lenX) : 0.0;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = lenY > 1e-5 ? (1.0 / lenY) : 0.0;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}

void FsrEasuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c) {
    vec2 v;
    v.x = (off.x * dir.x) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len2;
    float d2 = min(dot(v, v), clp);
    float wB = 0.4 * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB - (9.0 / 16.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

void main() {
    vec2 pp = v_uv * u_src_size - vec2(0.5);
    vec2 fp = floor(pp);
    pp -= fp;
    vec2 base = (fp + vec2(0.5)) * u_inv_src_size;
    vec2 t = u_inv_src_size;

    vec3 b = texture(u_tex, base + vec2( 0.0, -1.0) * t).rgb;
    vec3 c = texture(u_tex, base + vec2( 1.0, -1.0) * t).rgb;
    vec3 e = texture(u_tex, base + vec2(-1.0,  0.0) * t).rgb;
    vec3 f = texture(u_tex, base + vec2( 0.0,  0.0) * t).rgb;
    vec3 g = texture(u_tex, base + vec2( 1.0,  0.0) * t).rgb;
    vec3 h = texture(u_tex, base + vec2( 2.0,  0.0) * t).rgb;
    vec3 i = texture(u_tex, base + vec2(-1.0,  1.0) * t).rgb;
    vec3 j = texture(u_tex, base + vec2( 0.0,  1.0) * t).rgb;
    vec3 k = texture(u_tex, base + vec2( 1.0,  1.0) * t).rgb;
    vec3 l = texture(u_tex, base + vec2( 2.0,  1.0) * t).rgb;
    vec3 n = texture(u_tex, base + vec2( 0.0,  2.0) * t).rgb;
    vec3 o = texture(u_tex, base + vec2( 1.0,  2.0) * t).rgb;

    float bL = FsrLuma(b), cL = FsrLuma(c);
    float eL = FsrLuma(e), fL = FsrLuma(f), gL = FsrLuma(g), hL = FsrLuma(h);
    float iL = FsrLuma(i), jL = FsrLuma(j), kL = FsrLuma(k), lL = FsrLuma(l);
    float nL = FsrLuma(n), oL = FsrLuma(o);

    vec2 dir = vec2(0.0);
    float len = 0.0;
    FsrEasuSet(dir, len, pp, true,  false, false, false, bL, eL, fL, gL, jL);
    FsrEasuSet(dir, len, pp, false, true,  false, false, cL, fL, gL, hL, kL);
    FsrEasuSet(dir, len, pp, false, false, true,  false, fL, iL, jL, kL, nL);
    FsrEasuSet(dir, len, pp, false, false, false, true,  gL, jL, kL, lL, oL);

    float dirR = dot(dir, dir);
    if (dirR < (1.0 / 32768.0)) {
        dir = vec2(1.0, 0.0);
    } else {
        dir *= inversesqrt(dirR);
    }
    len *= 0.5;
    len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 - 0.29 * len;
    float clp = 1.0 / lob;

    vec3 min4 = min(min(f, g), min(j, k));
    vec3 max4 = max(max(f, g), max(j, k));

    vec3 aC = vec3(0.0);
    float aW = 0.0;
    FsrEasuTap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, b);
    FsrEasuTap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, c);
    FsrEasuTap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, e);
    FsrEasuTap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, f);
    FsrEasuTap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, g);
    FsrEasuTap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, h);
    FsrEasuTap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, i);
    FsrEasuTap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, j);
    FsrEasuTap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, k);
    FsrEasuTap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, l);
    FsrEasuTap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, n);
    FsrEasuTap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, o);

    vec3 res = clamp(aC / max(aW, 1e-5), min4, max4);
    o_color = vec4(res, 1.0);
}
)";

// AMD FidelityFX FSR 1.0 RCAS (5-tap contrast-adaptive sharpening with noise floor & zero ringing).
constexpr const char* kFsr1RcasFs = R"(
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_inv_size;
uniform float u_sharpness;
out vec4 o_color;

float RcasLuma(vec3 c) {
    return 0.5 * c.g + 0.25 * (c.r + c.b);
}

void main() {
    vec3 b = texture(u_tex, v_uv + vec2( 0.0, -1.0) * u_inv_size).rgb;
    vec3 d = texture(u_tex, v_uv + vec2(-1.0,  0.0) * u_inv_size).rgb;
    vec3 e = texture(u_tex, v_uv).rgb;
    vec3 f = texture(u_tex, v_uv + vec2( 1.0,  0.0) * u_inv_size).rgb;
    vec3 h = texture(u_tex, v_uv + vec2( 0.0,  1.0) * u_inv_size).rgb;

    float bL = RcasLuma(b), dL = RcasLuma(d), eL = RcasLuma(e), fL = RcasLuma(f), hL = RcasLuma(h);
    float nz = 0.25 * (bL + dL + fL + hL) - eL;
    float rng = max(max(max(bL, dL), max(fL, hL)), eL) - min(min(min(bL, dL), min(fL, hL)), eL);
    nz = clamp(abs(nz) / max(rng, 1e-4), 0.0, 1.0);
    nz = -0.5 * nz + 1.0;

    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));
    vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1e-4));
    vec3 hitMax = (max(mx4, e) - vec3(1.0)) / max(vec3(4.0) - 4.0 * mn4, vec3(1e-4));
    vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * u_sharpness * nz;

    vec3 outColor = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    o_color = vec4(clamp(outColor, 0.0, 1.0), 1.0);
}
)";

// Lightweight FSRCNNX/ESPCN-style sub-pixel residual CNN (3 passes + RCAS, RGBA8 FBO compatible).
// Pass 1 (source res): 3x3 oriented feature extraction (Gx, Gy, Diag, Laplacian).
constexpr const char* kNeuralFeat1Fs = R"(
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_inv_src_size;
out vec4 o_color;

float Luma(vec2 uv) {
    vec3 c = texture(u_tex, uv).rgb;
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

void main() {
    vec2 t = u_inv_src_size;
    float tl = Luma(v_uv + vec2(-1.0, -1.0) * t);
    float tc = Luma(v_uv + vec2( 0.0, -1.0) * t);
    float tr = Luma(v_uv + vec2( 1.0, -1.0) * t);
    float ml = Luma(v_uv + vec2(-1.0,  0.0) * t);
    float mc = Luma(v_uv);
    float mr = Luma(v_uv + vec2( 1.0,  0.0) * t);
    float bl = Luma(v_uv + vec2(-1.0,  1.0) * t);
    float bc = Luma(v_uv + vec2( 0.0,  1.0) * t);
    float br = Luma(v_uv + vec2( 1.0,  1.0) * t);

    float gx = ((tr + 2.0 * mr + br) - (tl + 2.0 * ml + bl)) * 0.25;
    float gy = ((bl + 2.0 * bc + br) - (tl + 2.0 * tc + tr)) * 0.25;
    float gd = ((tr + bl) - (tl + br)) * 0.5;
    float lap = mc - 0.125 * (tl + tc + tr + ml + mr + bl + bc + br);

    vec4 f = vec4(gx, gy, gd, lap) * 2.2;
    f = f / (vec4(1.0) + abs(f));
    o_color = f * 0.5 + 0.5;
}
)";

// Pass 2 (source res): 3x3 non-linear feature mapping to 4 sub-pixel high-frequency residuals (TL, TR, BL, BR).
constexpr const char* kNeuralSubpixFs = R"(
in vec2 v_uv;
uniform sampler2D u_feat;
uniform vec2 u_inv_src_size;
out vec4 o_color;

vec4 Feat(vec2 uv) {
    return texture(u_feat, uv) * 2.0 - 1.0;
}

void main() {
    vec2 t = u_inv_src_size;
    vec4 tl = Feat(v_uv + vec2(-1.0, -1.0) * t);
    vec4 tc = Feat(v_uv + vec2( 0.0, -1.0) * t);
    vec4 tr = Feat(v_uv + vec2( 1.0, -1.0) * t);
    vec4 ml = Feat(v_uv + vec2(-1.0,  0.0) * t);
    vec4 mc = Feat(v_uv);
    vec4 mr = Feat(v_uv + vec2( 1.0,  0.0) * t);
    vec4 bl = Feat(v_uv + vec2(-1.0,  1.0) * t);
    vec4 bc = Feat(v_uv + vec2( 0.0,  1.0) * t);
    vec4 br = Feat(v_uv + vec2( 1.0,  1.0) * t);

    // Coherent edge continuation across neighbors (suppresses isolated noise, sharpens continuous edges).
    float vx = 0.5 * mc.x + 0.25 * (tc.x + bc.x);
    float hy = 0.5 * mc.y + 0.25 * (ml.y + mr.y);
    float d1 = 0.5 * mc.z + 0.25 * (tr.z + bl.z);
    float d2 = 0.5 * mc.z + 0.25 * (tl.z + br.z);
    float diag = abs(d1) >= abs(d2) ? d1 : d2;

    // Non-linear gating (soft threshold so smooth gradients stay completely noise-free).
    float edgeMag = length(vec2(vx, hy));
    float gate = smoothstep(0.03, 0.22, edgeMag + abs(mc.w));

    // Sub-pixel residual prediction for the 4 quadrants (TL, TR, BL, BR) of this source pixel.
    float stepX = 0.24 * vx * gate;
    float stepY = 0.24 * hy * gate;
    float stepD = 0.14 * diag * gate;
    float detail = 0.28 * mc.w * gate;

    float rTL = -stepX - stepY - stepD + detail;
    float rTR =  stepX - stepY + stepD + detail;
    float rBL = -stepX + stepY + stepD + detail;
    float rBR =  stepX + stepY - stepD + detail;

    vec4 r4 = clamp(vec4(rTL, rTR, rBL, rBR), vec4(-0.5), vec4(0.5)) * 2.0;
    o_color = r4 * 0.5 + 0.5;
}
)";

// Pass 3 (output res): Edge-adaptive base + sub-pixel residual synthesis with 3x3 envelope clamp.
constexpr const char* kNeuralSynthFs = R"(
in vec2 v_uv;
uniform sampler2D u_tex;
uniform sampler2D u_subpix;
uniform vec2 u_src_size;
uniform vec2 u_inv_src_size;
out vec4 o_color;

void main() {
    vec2 pos = v_uv * u_src_size;
    vec2 cell = floor(pos);
    vec2 frac = pos - cell;
    vec2 center = (cell + vec2(0.5)) * u_inv_src_size;
    vec2 t = u_inv_src_size;

    // Catmull-Rom 16-tap cubic base for smooth, alias-free curves at 2x+ upscaling.
    vec2 pp = pos - vec2(0.5);
    vec2 fp = floor(pp);
    vec2 f = pp - fp;
    vec2 f2 = f * f;
    vec2 f3 = f2 * f;

    vec2 w0 = -0.5 * f3 + f2 - 0.5 * f;
    vec2 w1 =  1.5 * f3 - 2.5 * f2 + 1.0;
    vec2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
    vec2 w3 =  0.5 * f3 - 0.5 * f2;

    // Combine inner taps for 9-fetch hardware-bilinear Catmull-Rom.
    vec2 w12 = w1 + w2;
    vec2 tc0 = (fp - vec2(0.5)) * t;
    vec2 tc12 = (fp + vec2(0.5) + w2 / max(w12, vec2(1e-5))) * t;
    vec2 tc3 = (fp + vec2(2.5)) * t;

    vec3 base =
        (texture(u_tex, vec2(tc0.x,  tc0.y)).rgb  * w0.x  +
         texture(u_tex, vec2(tc12.x, tc0.y)).rgb  * w12.x +
         texture(u_tex, vec2(tc3.x,  tc0.y)).rgb  * w3.x) * w0.y +
        (texture(u_tex, vec2(tc0.x,  tc12.y)).rgb * w0.x  +
         texture(u_tex, vec2(tc12.x, tc12.y)).rgb * w12.x +
         texture(u_tex, vec2(tc3.x,  tc12.y)).rgb * w3.x) * w12.y +
        (texture(u_tex, vec2(tc0.x,  tc3.y)).rgb  * w0.x  +
         texture(u_tex, vec2(tc12.x, tc3.y)).rgb  * w12.x +
         texture(u_tex, vec2(tc3.x,  tc3.y)).rgb  * w3.x) * w3.y;

    // Bilinearly sample the 4 predicted sub-pixel residuals (TL, TR, BL, BR).
    vec4 r4 = (texture(u_subpix, center) * 2.0 - 1.0) * 0.5;
    float topR = mix(r4.x, r4.y, frac.x);
    float botR = mix(r4.z, r4.w, frac.x);
    float deltaLuma = mix(topR, botR, frac.y);

    // Local 3x3 min/max clamp guarantees zero ringing or hallucinated halos.
    vec3 c00 = texture(u_tex, center + vec2(-1.0, -1.0) * t).rgb;
    vec3 c10 = texture(u_tex, center + vec2( 0.0, -1.0) * t).rgb;
    vec3 c20 = texture(u_tex, center + vec2( 1.0, -1.0) * t).rgb;
    vec3 c01 = texture(u_tex, center + vec2(-1.0,  0.0) * t).rgb;
    vec3 c11 = texture(u_tex, center).rgb;
    vec3 c21 = texture(u_tex, center + vec2( 1.0,  0.0) * t).rgb;
    vec3 c02 = texture(u_tex, center + vec2(-1.0,  1.0) * t).rgb;
    vec3 c12 = texture(u_tex, center + vec2( 0.0,  1.0) * t).rgb;
    vec3 c22 = texture(u_tex, center + vec2( 1.0,  1.0) * t).rgb;

    vec3 mn = min(min(min(c00, c10), min(c20, c01)), min(min(c11, c21), min(min(c02, c12), c22)));
    vec3 mx = max(max(max(c00, c10), max(c20, c01)), max(max(c11, c21), max(max(c02, c12), c22)));

    vec3 outColor = clamp(base + vec3(deltaLuma), mn, mx);
    o_color = vec4(clamp(outColor, 0.0, 1.0), 1.0);
}
)";

std::uint32_t MapPadButtonsToMoonlight(const input::PadState& pad) {
    using B = input::PadButton;
    std::uint32_t mask = 0;
    if (pad.Down(B::DpadUp)) mask |= 0x0001u;
    if (pad.Down(B::DpadDown)) mask |= 0x0002u;
    if (pad.Down(B::DpadLeft)) mask |= 0x0004u;
    if (pad.Down(B::DpadRight)) mask |= 0x0008u;
    if (pad.Down(B::Start)) mask |= 0x0010u;
    if (pad.Down(B::Select)) mask |= 0x0020u;
    if (pad.Down(B::L3)) mask |= 0x0040u;
    if (pad.Down(B::R3)) mask |= 0x0080u;
    if (pad.Down(B::L1)) mask |= 0x0100u;
    if (pad.Down(B::R1)) mask |= 0x0200u;
    if (pad.Down(B::South)) mask |= 0x1000u;
    if (pad.Down(B::East)) mask |= 0x2000u;
    if (pad.Down(B::West)) mask |= 0x4000u;
    if (pad.Down(B::North)) mask |= 0x8000u;
    return mask;
}

std::int16_t AxisToInt16(float v) {
    const float clamped = std::clamp(v, -1.0f, 1.0f);
    return static_cast<std::int16_t>(std::lround(clamped * 32767.0f));
}

std::uint8_t TriggerToUint8(float v) {
    const float clamped = std::clamp(v, 0.0f, 1.0f);
    return static_cast<std::uint8_t>(std::lround(clamped * 255.0f));
}

int TouchModeToIndex(streaming::TrackpadMode m) {
    switch (m) {
    case streaming::TrackpadMode::Natural:
        return 0;
    case streaming::TrackpadMode::Direct:
        return 1;
    case streaming::TrackpadMode::Off:
        return 2;
    }
    return 0;
}

streaming::TrackpadMode IndexToTouchMode(int idx) {
    if (idx == 1) {
        return streaming::TrackpadMode::Direct;
    }
    if (idx == 2) {
        return streaming::TrackpadMode::Off;
    }
    return streaming::TrackpadMode::Natural;
}

int UpscalerModeToIndex(streaming::UpscalerMode m) {
    switch (m) {
    case streaming::UpscalerMode::Auto:
        return 0;
    case streaming::UpscalerMode::Fsr1Sharp:
        return 1;
    case streaming::UpscalerMode::Fsr1Smooth:
        return 2;
    case streaming::UpscalerMode::Neural:
        return 3;
    case streaming::UpscalerMode::Off:
        return 4;
    }
    return 0;
}

streaming::UpscalerMode IndexToUpscalerMode(int idx) {
    switch (idx) {
    case 1:
        return streaming::UpscalerMode::Fsr1Sharp;
    case 2:
        return streaming::UpscalerMode::Fsr1Smooth;
    case 3:
        return streaming::UpscalerMode::Neural;
    case 4:
        return streaming::UpscalerMode::Off;
    default:
        return streaming::UpscalerMode::Auto;
    }
}

int DefaultSharpnessPct(streaming::UpscalerMode eff_up, bool is_upscaling) {
    switch (eff_up) {
    case streaming::UpscalerMode::Fsr1Sharp:
        return 70;
    case streaming::UpscalerMode::Fsr1Smooth:
        return 45;
    case streaming::UpscalerMode::Neural:
        return 55;
    case streaming::UpscalerMode::Auto:
        return is_upscaling ? 70 : 0;
    case streaming::UpscalerMode::Off:
        return 0;
    }
    return 0;
}

int QualityPresetToIndex(streaming::QualityPreset p) {
    switch (p) {
    case streaming::QualityPreset::Auto:
        return 0;
    case streaming::QualityPreset::UltraLan:
        return 1;
    case streaming::QualityPreset::Balanced:
        return 2;
    case streaming::QualityPreset::LowLatency:
        return 3;
    case streaming::QualityPreset::Cellular:
        return 4;
    }
    return 0;
}

streaming::QualityPreset IndexToQualityPreset(int idx) {
    switch (idx) {
    case 1:
        return streaming::QualityPreset::UltraLan;
    case 2:
        return streaming::QualityPreset::Balanced;
    case 3:
        return streaming::QualityPreset::LowLatency;
    case 4:
        return streaming::QualityPreset::Cellular;
    default:
        return streaming::QualityPreset::Auto;
    }
}

int CodecToIndex(streaming::Codec c) {
    switch (c) {
    case streaming::Codec::Auto:
        return 0;
    case streaming::Codec::Av1:
        return 1;
    case streaming::Codec::Hevc:
        return 2;
    case streaming::Codec::H264:
        return 3;
    case streaming::Codec::DenWave:
        return 4;
    }
    return 0;
}

streaming::Codec IndexToCodec(int idx) {
    switch (idx) {
    case 1:
        return streaming::Codec::Av1;
    case 2:
        return streaming::Codec::Hevc;
    case 3:
        return streaming::Codec::H264;
    case 4:
        return streaming::Codec::DenWave;
    default:
        return streaming::Codec::Auto;
    }
}

int AudioModeToIndex(streaming::AudioMode m) {
    switch (m) {
    case streaming::AudioMode::Stereo:
        return 0;
    case streaming::AudioMode::Surround51:
        return 1;
    case streaming::AudioMode::Surround71:
        return 2;
    }
    return 0;
}

streaming::AudioMode IndexToAudioMode(int idx) {
    if (idx == 1) {
        return streaming::AudioMode::Surround51;
    }
    if (idx == 2) {
        return streaming::AudioMode::Surround71;
    }
    return streaming::AudioMode::Stereo;
}

int FramePacingToIndex(streaming::FramePacingMode m) {
    switch (m) {
    case streaming::FramePacingMode::WarpLowLatency:
        return 0;
    case streaming::FramePacingMode::Balanced:
        return 1;
    case streaming::FramePacingMode::Smooth:
        return 2;
    }
    return 0;
}

streaming::FramePacingMode IndexToFramePacing(int idx) {
    if (idx == 1) {
        return streaming::FramePacingMode::Balanced;
    }
    if (idx == 2) {
        return streaming::FramePacingMode::Smooth;
    }
    return streaming::FramePacingMode::WarpLowLatency;
}

const std::vector<std::string>& ResolutionValues() {
    static const std::vector<std::string> kVals = {"auto", "native", "2160p", "1440p",
                                                   "1080p", "720p", "540p", "480p"};
    return kVals;
}

const std::vector<std::string>& ResolutionLabels() {
    static const std::vector<std::string> kLabels = {
        "Automatic", "Display native", "4K (2160p)", "1440p", "1080p", "720p", "540p", "480p"};
    return kLabels;
}

const std::vector<std::string>& FpsValues() {
    static const std::vector<std::string> kVals = {"auto", "120", "90", "60", "30"};
    return kVals;
}

const std::vector<std::string>& FpsLabels() {
    static const std::vector<std::string> kLabels = {"Automatic", "120 FPS", "90 FPS", "60 FPS", "30 FPS"};
    return kLabels;
}

int ValueIndex(const std::vector<std::string>& vals, const std::string& cur) {
    for (std::size_t i = 0; i < vals.size(); ++i) {
        if (vals[i] == cur) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

bool SettingsRequireRestart(const streaming::StreamSettings& active,
                            const streaming::StreamSettings& edited,
                            bool live_bitrate) {
    if (active.auto_quality != edited.auto_quality ||
        active.quality_preset != edited.quality_preset ||
        active.resolution != edited.resolution ||
        active.fps != edited.fps ||
        active.codec != edited.codec ||
        active.hdr != edited.hdr ||
        active.virtual_display != edited.virtual_display ||
        active.audio_mode != edited.audio_mode) {
        return true;
    }
    if (!live_bitrate && active.bitrate_kbps != edited.bitrate_kbps) {
        return true;
    }
    return false;
}

class ArtemisStreamScreen;

ArtemisStreamScreen*& LiveStreamScreen() {
    static ArtemisStreamScreen* instance = nullptr;
    return instance;
}

class ArtemisStreamScreen final : public ui::Page {
public:
    ArtemisStreamScreen() {
        LiveStreamScreen() = this;
    }

    ~ArtemisStreamScreen() override {
        if (LiveStreamScreen() == this) {
            LiveStreamScreen() = nullptr;
        }
        session_.Stop();
        pal::SetStreamKeepAwake(false);
        if (Svc().window) {
            pal::RequestMainRefresh(*Svc().window, 0.0f);
        }
        if (Svc().input) {
            Svc().input->SetNavFromPads(true);
        }
        DestroyGlResources();
    }

    void StopForExit() {
        leaving_ = true;
        CloseRemoteKeyboard(false);
        video_pan_y_ = 0.0f;
        session_.Stop();
        pal::SetStreamKeepAwake(false);
        if (Svc().window) {
            pal::RequestMainRefresh(*Svc().window, 0.0f);
        }
        if (Svc().input) {
            Svc().input->SetNavFromPads(true);
        }
    }

    bool Immersive() const override {
        return true;
    }

    std::vector<ui::Hint> Hints() const override {
        return {};
    }

    void Build() override {
        if (!started_) {
            BeginStream();
        }

        // Left side menu matching PlayerScreen::BuildMenu.
        Root().axis = ui::Axis::Row;
        Root().align = ui::Align::Stretch;
        Root().justify = ui::Align::Start;

        if (!menu_open_) {
            return;
        }

        const ui::Theme& theme = *Svc().theme;
        const gfx::Rect active_area = menu_area_.w > 0 ? menu_area_ : last_area_;
        menu_ = PlaceMenu(active_area, false);
        const bool full_portrait = active_area.w > 0 && active_area.h > active_area.w;

        ui::Node* panel = Root().Add(ui::MakeBox(ui::Axis::Column, 10));
        panel->id = "artemis_stream.menu";
        if (full_portrait) {
            panel->grow = 1;
        } else {
            panel->width = menu_.panel.w;
        }
        panel->background = theme.dialog;
        const Services::SafePadding safe = SafeMargins();
        panel->pad_left = std::max(24.0f, safe.left + 12.0f);
        panel->pad_right = 24.0f + safe.right;
        panel->pad_top = std::max(26.0f, safe.top + 10.0f);
        panel->pad_bottom = std::max(26.0f, safe.bottom + 10.0f);

        const auto stats = session_.Stats();
        menu_built_emuden_host_ = stats.is_emuden_host;
        const bool main = menu_view_ == MenuView::Main;
        const std::string title = main ? (app_title_.empty() ? "PC Stream" : app_title_)
                                       : "Stream settings";
        std::string subtitle;
        if (main) {
            subtitle = host_name_;
            if (!stats.status_text.empty()) {
                subtitle += "  \xC2\xB7  " + stats.status_text;
            }
            if (stats.virtual_display_active) {
                subtitle += "  \xC2\xB7  Virtual Display";
            }
        } else {
            subtitle = app_title_.empty() ? host_name_ : app_title_;
        }
        panel->Emplace<ui::Label>(title, theme.text_heading, gfx::FONT_BOLD);
        auto* sub = panel->Emplace<ui::Label>(subtitle, theme.text_small);
        sub->tone = ui::Tone::Dim;
        sub->pad_bottom = 8;

        ui::Node* list = panel->Add(ui::MakeList(6));
        list->id = "artemis_stream.menu_list";
        if (main) {
            BuildMenuMain(list, stats);
        } else {
            BuildMenuSettings(list, stats);
        }

        if (Svc().input && !Svc().input->TouchOnly()) {
            auto* hints = panel->Emplace<HintLine>(
                Svc().input->ActiveFamily(),
                std::vector<HintLine::Item>{{input::Nav::Confirm, "Select"},
                                            {input::Nav::Back, main ? "Resume" : "Back"}});
            hints->pad_top = 6;
        } else if (!main) {
            auto* back = panel->Emplace<ui::Button>("Back", [this] { OnNav(input::Nav::Back); });
            back->id = "artemis_stream.back";
        }
    }

    bool OnNav(input::Nav nav) override {
        if (!menu_open_) {
            return false;
        }
        if (nav == input::Nav::Up || nav == input::Nav::Down) {
            return WrapMenuFocus(nav);
        }
        if (nav != input::Nav::Back) {
            return false;
        }
        if (menu_view_ == MenuView::Settings) {
            ShowMenuView(MenuView::Main, "artemis_stream.settings");
        } else {
            SetMenuOpen(false);
        }
        return true;
    }

    void OnHide() override {
        CloseRemoteKeyboard(false);
        video_pan_y_ = 0.0f;
        session_.Stop();
        pal::SetStreamKeepAwake(false);
        if (Svc().window) {
            pal::RequestMainRefresh(*Svc().window, 0.0f);
        }
        if (Svc().input) {
            Svc().input->SetNavFromPads(true);
        }
    }

    void Update(ui::Context&) override {
        if (leaving_) {
            return;
        }
        const bool hidden = pal::MainWindowHidden();
        if (hidden != stream_suspended_) {
            stream_suspended_ = hidden;
            if (hidden) {
                CloseRemoteKeyboard(false);
                video_pan_y_ = 0.0f;
                DispatchTouchActions(touch_router_.CancelAllTouches());
                ReleaseHostGamepad();
                active_fingers_.clear();
                touch_router_.Reset();
                session_.SetSuspended(true);
                log::Info("artemis", "Screen turned off/hidden; keeping PC stream alive (suspended).");
            } else {
                session_.SetSuspended(false);
                wait_release_ = true;
                if (Svc().window) {
                    const auto caps = artemis::LocalClientCaps();
                    if (caps.display_refresh_hz > 0) {
                        pal::RequestMainRefresh(*Svc().window,
                                                static_cast<float>(caps.display_refresh_hz));
                    }
                    applied_refresh_hz_ = 0;
                }
                log::Info("artemis", "Screen turned on; resuming PC stream.");
            }
        }
        if (!focus_after_build_.empty()) {
            if (ui::Node* node = Root().FindById(focus_after_build_)) {
                SetFocus(node, false);
            }
            focus_after_build_.clear();
        }
        const auto stats = session_.Stats();
        if (stats.target_fps > 0 && stats.target_fps != applied_refresh_hz_ && Svc().window) {
            pal::RequestMainRefresh(*Svc().window, static_cast<float>(stats.target_fps));
            applied_refresh_hz_ = stats.target_fps;
        }
        if (stats.state == streaming::StreamState::Failed) {
            const std::string msg = stats.error.empty() ? "PC stream failed." : stats.error;
            DisconnectAndLeave(msg);
            return;
        }
        if (stats.state == streaming::StreamState::Disconnected && had_stream_) {
            DisconnectAndLeave("PC stream ended.");
            return;
        }
        if (stats.state == streaming::StreamState::Streaming) {
            had_stream_ = true;
        }
        if (menu_open_ && menu_view_ == MenuView::Settings &&
            stats.is_emuden_host != menu_built_emuden_host_) {
            Rebuild(true);
        }

        if (!stream_suspended_ && !menu_open_ && stats.state == streaming::StreamState::Streaming) {
            FeedGamepad();
        }
        UpdateRemoteKeyboard(stats);
    }

    bool OnEvent(const input::Event& event) override {
        using Type = input::Event::Type;
        if (event.type == Type::Nav && !event.repeat &&
            (event.nav == input::Nav::Menu || event.nav == input::Nav::Home)) {
            SetMenuOpen(!menu_open_);
            return true;
        }
        if (!menu_open_ && event.type == Type::Nav && !event.repeat && event.nav == input::Nav::Back) {
            if (session_.State() == streaming::StreamState::Connecting &&
                !had_stream_ && !has_first_frame_) {
                DisconnectAndLeave();
                return true;
            }
            SetMenuOpen(true);
            return true;
        }

        if (menu_open_) {
            return false; // Let ui::Page handle overlay menu navigation & clicks.
        }

        // Route multi-touch fingers and desktop mouse events to TouchInputRouter.
        const double now = pal::NowSeconds();
        if (event.type == Type::FingerDown || event.type == Type::FingerMove ||
            event.type == Type::FingerUp) {
            const float scale = Svc().canvas ? Svc().canvas->Scale() : 1.0f;
            const float lx = event.x / std::max(0.1f, scale);
            const float ly = event.y / std::max(0.1f, scale);
            const int pid = static_cast<int>(event.finger & 0x7FFFFFFFu);

            if (event.type == Type::FingerDown) {
                if (active_fingers_.empty()) {
                    touch_gesture_start_ = now;
                    touch_max_fingers_ = 1;
                    touch_max_travel_ = 0.0;
                }
                active_fingers_[pid] = {lx, ly, lx, ly};
                touch_max_fingers_ = std::max(touch_max_fingers_, static_cast<int>(active_fingers_.size()));
            } else if (event.type == Type::FingerMove) {
                if (auto it = active_fingers_.find(pid); it != active_fingers_.end()) {
                    it->second.last_x = lx;
                    it->second.last_y = ly;
                    touch_max_travel_ = std::max(
                        touch_max_travel_,
                        static_cast<double>(std::hypot(lx - it->second.start_x, ly - it->second.start_y)));
                }
            } else {
                bool open_touch_menu = false;
                if (auto it = active_fingers_.find(pid); it != active_fingers_.end()) {
                    touch_max_travel_ = std::max(
                        touch_max_travel_,
                        static_cast<double>(std::hypot(lx - it->second.start_x, ly - it->second.start_y)));
                    const bool corner_start =
                        it->second.start_x >= 0.0f && it->second.start_x < MENU_CORNER &&
                        it->second.start_y >= 0.0f && it->second.start_y < MENU_CORNER;
                    active_fingers_.erase(it);
                    if (active_fingers_.empty()) {
                        const double dur = now - touch_gesture_start_;
                        const bool three_finger_tap =
                            touch_max_fingers_ >= 3 && dur <= 0.45 && touch_max_travel_ <= 32.0;
                        const bool corner_tap =
                            touch_max_fingers_ == 1 && dur <= 0.25 && touch_max_travel_ <= 12.0 &&
                            corner_start && lx >= 0.0f && lx < MENU_CORNER &&
                            ly >= 0.0f && ly < MENU_CORNER;
                        open_touch_menu = three_finger_tap || corner_tap;
                    }
                }
                if (open_touch_menu) {
                    if (touch_router_.Mode() == streaming::TrackpadMode::Off) {
                        DispatchTouchActions(touch_router_.CancelAllTouches());
                    } else {
                        touch_router_.Reset();
                    }
                    SetMenuOpen(true);
                    return true;
                }
            }

            const auto [rx, ry] = ToRefCoords(event.x, event.y);
            std::vector<streaming::RoutedInputAction> actions;
            if (event.type == Type::FingerDown) {
                actions = touch_router_.OnTouchDown(pid, rx, ry, now);
            } else if (event.type == Type::FingerMove) {
                actions = touch_router_.OnTouchMove(pid, rx, ry, now);
            } else if (event.canceled) {
                actions = touch_router_.OnTouchCancel(pid, rx, ry, now);
            } else {
                actions = touch_router_.OnTouchUp(pid, rx, ry, now);
                if (touch_router_.Mode() == streaming::TrackpadMode::Off &&
                    current_frame_.height > 0) {
                    has_direct_touch_interaction_ = true;
                    last_direct_touch_norm_y_ = static_cast<float>(
                        std::clamp(ry / static_cast<double>(current_frame_.height), 0.0, 1.0));
                }
            }
            DispatchTouchActions(actions);
            return true;
        }

        if (!event.touch_synthetic &&
            (event.type == Type::PointerDown || event.type == Type::PointerMove ||
             event.type == Type::PointerUp)) {
            const auto [rx, ry] = ToRefCoords(event.x, event.y);
            std::vector<streaming::RoutedInputAction> actions;
            if (event.type == Type::PointerDown) {
                actions = touch_router_.OnTouchDown(0, rx, ry, now);
            } else if (event.type == Type::PointerMove) {
                actions = touch_router_.OnTouchMove(0, rx, ry, now);
            } else {
                actions = touch_router_.OnTouchUp(0, rx, ry, now);
            }
            DispatchTouchActions(actions);
            return true;
        }

        if (event.type == Type::Wheel && std::abs(event.dy) > 0.01f) {
            const auto clicks = static_cast<std::int16_t>(std::lround(event.dy * 120.0f));
            const auto pkt = streaming::EncodeMouseScrollPacket(clicks);
            session_.SendInputPacket(pkt);
            return true;
        }

        return true;
    }

    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        last_area_ = area;
        if (stream_suspended_ || pal::MainWindowHidden()) {
            return;
        }
        gfx::Canvas& canvas = *ctx.canvas;
        canvas.FillRect(area, gfx::Color::Rgb(0x000000));

        // Fetch newest decoded frame if available.
        pal::media::DecodedVideoFrame next_frame;
        if (session_.TakeLatestFrame(uploaded_seq_, next_frame)) {
            current_frame_ = std::move(next_frame);
            frame_dirty_ = true;
            touch_router_.SetReferenceSize(current_frame_.width, current_frame_.height);
        }

        if (current_frame_.HasData() && current_frame_.width > 0 && current_frame_.height > 0) {
            has_first_frame_ = true;
            const gfx::Rect base_dst = gfx::FitRect(current_frame_.width, current_frame_.height, area);
            float target_pan_y = 0.0f;
            if (remote_kb_open_ && !menu_open_) {
                const float covered = pal::GetTextInput().CoveredShare();
                const float top_n =
                    (host_text_state_.active && host_text_state_.has_rect)
                        ? host_text_state_.norm_top
                        : std::clamp(last_direct_touch_norm_y_ - 0.025f, 0.0f, 1.0f);
                const float bot_n =
                    (host_text_state_.active && host_text_state_.has_rect)
                        ? host_text_state_.norm_bottom
                        : std::clamp(last_direct_touch_norm_y_ + 0.025f, 0.0f, 1.0f);
                target_pan_y = ComputeKeyboardVideoPanY(
                    {area.y, area.h, base_dst.y, base_dst.h, covered, top_n, bot_n});
            }
            video_pan_y_ = StepViewportPanY(video_pan_y_, target_pan_y, ctx.dt);
            gfx::Rect dst = base_dst;
            dst.y += video_pan_y_;
            last_video_rect_ = dst;
            DrawVideoFrame(canvas, dst);
        } else {
            video_pan_y_ = 0.0f;
            last_video_rect_ = area;
            DrawConnectingCard(ctx, area);
        }

        if (show_perf_hud_) {
            DrawPerfHud(ctx, area);
        }

        if (menu_open_) {
            canvas.FillRect(area, ctx.theme->scrim);
            const MenuLayout layout = PlaceMenu(area, false);
            const bool size_changed =
                menu_area_.w != area.w || menu_area_.h != area.h || layout.panel.w != menu_.panel.w;
            menu_area_ = area;
            if (size_changed) {
                Rebuild(true);
            }
            Page::Draw(ctx, area);
        }
    }

private:
    enum class MenuView { Main, Settings };

    static void AddMenuRows(ui::Node* list, std::vector<ui::RowSpec> rows) {
        for (ui::RowSpec& spec : rows) {
            const float h = spec.description.empty() ? MENU_ROW_HEIGHT : 0.0f;
            std::vector<ui::RowSpec> one;
            one.push_back(std::move(spec));
            AddRows(list, std::move(one), h);
        }
    }

    bool WrapMenuFocus(input::Nav nav) {
        ui::Node* list = Root().FindById("artemis_stream.menu_list");
        if (!list || !Focus() || ui::FindFocusTarget(Root(), Focus(), nav)) {
            return false;
        }
        ui::Node* target = nullptr;
        for (const auto& child : list->Children()) {
            if (child->focusable && (!target || nav == input::Nav::Up)) {
                target = child.get();
            }
        }
        if (!target || target == Focus()) {
            return false;
        }
        SetFocus(target);
        return true;
    }

    void ShowMenuView(MenuView view, std::string focus = {}) {
        const bool same = view == menu_view_;
        menu_view_ = view;
        focus_after_build_ = std::move(focus);
        Rebuild(same);
    }

    void SaveStreamSetting(const char* key, const std::string& value, bool clears_host_preset) {
        store::Settings* s = Svc().settings;
        if (!s) {
            return;
        }
        s->SetBool("console.pcstream.defaults_v2", true);
        s->SetString(std::string("console.pcstream.") + key, value);
        if (clears_host_preset && !host_id_.empty()) {
            const std::string preset_key = "streaming.host." + host_id_ + ".preset";
            if (s->Has(preset_key)) {
                s->Remove(preset_key);
                s->SetString("console.pcstream.auto_quality", edit_settings_.auto_quality ? "true" : "false");
                s->SetString("console.pcstream.quality_preset",
                             streaming::ToString(edit_settings_.quality_preset));
                s->SetString("console.pcstream.frame_pacing",
                             streaming::ToString(edit_settings_.frame_pacing));
                s->SetString("console.pcstream.bitrate", std::to_string(edit_settings_.bitrate_kbps));
            }
        }
    }

    void UpdateRestartNeeded(bool live_bitrate) {
        const bool next = SettingsRequireRestart(active_settings_, edit_settings_, live_bitrate);
        if (next != settings_need_restart_) {
            settings_need_restart_ = next;
            if (menu_open_ && menu_view_ == MenuView::Settings) {
                Rebuild(true);
            }
        }
    }

    void ForceCloseActiveApp() {
        session_.SendAltF4();
        SetMenuOpen(false);
        Svc().stage->Toast("Sent Alt+F4 to " + host_name_, 2.5f);
    }

    void BuildMenuMain(ui::Node* list, const streaming::StreamStats& stats) {
        std::vector<ui::RowSpec> rows;
        rows.push_back(ActionRow("artemis_stream.resume", "Resume Stream", [this] { SetMenuOpen(false); }));

        rows.push_back(ChoiceRow(
            "artemis_stream.touch_mode", "Touch Mode",
            {"Trackpad (Natural)", "Trackpad (Direct)", "Direct Touch"},
            [this] { return TouchModeToIndex(touch_router_.Mode()); },
            [this](int idx) {
                const auto mode = IndexToTouchMode(idx);
                if (mode != streaming::TrackpadMode::Off) {
                    CloseRemoteKeyboard(false);
                }
                touch_router_.SetMode(mode);
                session_.SetRemoteCursorVisible(mode != streaming::TrackpadMode::Off);
                edit_settings_.trackpad_mode = mode;
                SaveStreamSetting("trackpad_mode", streaming::ToString(mode), false);
            }));

        if (pal::GetTextInput().Available()) {
            rows.push_back(ActionRow(
                "artemis_stream.keyboard", "Show keyboard",
                [this] {
                    SetMenuOpen(false);
                    OpenRemoteKeyboard(true, false);
                },
                "Opens the Android keyboard for the PC stream"));
        }

        rows.push_back(ChoiceRow(
            "artemis_stream.upscaler", "Upscaler",
            {"Auto (FSR 1)", "FSR 1 (Sharp)", "FSR 1 (Smooth)", "Neural CNN", "Off"},
            [this] { return UpscalerModeToIndex(upscaler_mode_); },
            [this](int idx) {
                upscaler_mode_ = IndexToUpscalerMode(idx);
                edit_settings_.upscaler = upscaler_mode_;
                SaveStreamSetting("upscaler", streaming::ToString(upscaler_mode_), false);
            }));

        rows.push_back(SliderRow(
            "artemis_stream.sharpness", "Sharpening", 0.0f, 100.0f, 5.0f,
            [this] {
                if (sharpness_pct_ >= 0) {
                    return static_cast<float>(std::clamp(sharpness_pct_, 0, 100));
                }
                return static_cast<float>(DefaultSharpnessPct(upscaler_mode_, last_is_upscaling_));
            },
            [this](float val) {
                const int pct = std::clamp(static_cast<int>(std::lround(val)), 0, 100);
                sharpness_pct_ = pct;
                edit_settings_.sharpness = pct;
                SaveStreamSetting("sharpness", std::to_string(pct), false);
            },
            [](float val) {
                const int pct = std::clamp(static_cast<int>(std::lround(val)), 0, 100);
                return pct <= 0 ? std::string("Off") : std::format("{}%", pct);
            }));

        rows.push_back(ToggleRow(
            "artemis_stream.perf_hud", "Performance HUD",
            [this] { return show_perf_hud_; },
            [this](bool on) {
                show_perf_hud_ = on;
                if (Svc().settings) {
                    Svc().settings->SetBool("console.pcstream.show_perf_hud", on);
                }
            }));

        rows.push_back(ValueRow(
            "artemis_stream.settings", "Stream settings",
            [this, w = stats.width, h = stats.height, fps = stats.target_fps] {
                if (settings_need_restart_) {
                    return std::string("Restart pending");
                }
                if (w > 0 && h > 0) {
                    return std::format("{}x{} {} fps", w, h, fps);
                }
                return std::string("Edit");
            },
            [this] {
                ShowMenuView(MenuView::Settings,
                             settings_need_restart_ ? "artemis_stream.apply_restart"
                                                    : "artemis_stream.set.bitrate");
            }));

        rows.push_back(ActionRow(
            "artemis_stream.force_close", "Force close app",
            [this] {
                GetStage().Confirm("Force close app?",
                                   "Sends Alt+F4 to the open app on " + host_name_ + ".",
                                   "Close app", [this] { ForceCloseActiveApp(); });
            },
            "Sends Alt+F4 to the PC host"));

        rows.push_back(ActionRow(
            "artemis_stream.disconnect", "Quit stream",
            [this] { DisconnectAndLeave(); },
            "Stops the stream and restores your PC's monitors"));

        AddMenuRows(list, std::move(rows));
    }

    void BuildMenuSettings(ui::Node* list, const streaming::StreamStats& stats) {
        const bool live_bitrate = stats.is_emuden_host;
        if (settings_need_restart_) {
            AddMenuRows(list, {ActionRow("artemis_stream.apply_restart", "Apply & restart stream",
                                         [this] { RestartStream(); },
                                         "Reconnects with the updated settings")});
        }

        auto make_bitrate_row = [&] {
            ui::RowSpec row = SliderRow(
                "artemis_stream.set.bitrate", "Bitrate", 0.0f, 150000.0f, 1000.0f,
                [this] { return static_cast<float>(edit_settings_.bitrate_kbps); },
                [this, live_bitrate](float val) {
                    const int raw = static_cast<int>(std::lround(val));
                    int kbps = 0;
                    if (raw <= 0 || (edit_settings_.bitrate_kbps == 2000 && raw < 2000)) {
                        kbps = 0;
                    } else {
                        kbps = std::clamp(raw, 2000, 150000);
                    }
                    edit_settings_.bitrate_kbps = kbps;
                    SaveStreamSetting("bitrate", std::to_string(kbps), true);
                    if (live_bitrate) {
                        session_.SetBitrateOverrideKbps(kbps);
                    }
                    UpdateRestartNeeded(live_bitrate);
                },
                [](float val) {
                    const int kbps = static_cast<int>(std::lround(val));
                    return kbps <= 0 ? std::string("Auto") : std::format("{} kbps", kbps);
                });
            row.description = live_bitrate ? "Applies live" : "Applies on restart";
            return row;
        };

        auto live_heading = ui::MakeHeading("Live");
        live_heading->pad_top = 8;
        live_heading->pad_bottom = 2;
        list->Add(std::move(live_heading));

        std::vector<ui::RowSpec> live_rows;
        if (live_bitrate) {
            live_rows.push_back(make_bitrate_row());
        }
        ui::RowSpec pacing_row = ChoiceRow(
            "artemis_stream.set.frame_pacing", "Frame pacing",
            {"Warp Low-Latency", "Balanced", "Smooth"},
            [this] { return FramePacingToIndex(edit_settings_.frame_pacing); },
            [this](int idx) {
                const auto mode = IndexToFramePacing(idx);
                edit_settings_.frame_pacing = mode;
                SaveStreamSetting("frame_pacing", streaming::ToString(mode), true);
                session_.SetFramePacingMode(mode);
            });
        pacing_row.description = "Applies live";
        live_rows.push_back(std::move(pacing_row));
        AddMenuRows(list, std::move(live_rows));

        auto restart_heading = ui::MakeHeading("Restart to apply");
        restart_heading->pad_top = 10;
        restart_heading->pad_bottom = 2;
        list->Add(std::move(restart_heading));

        std::vector<ui::RowSpec> restart_rows;
        if (!live_bitrate) {
            restart_rows.push_back(make_bitrate_row());
        }
        restart_rows.push_back(ToggleRow(
            "artemis_stream.set.auto_quality", "Automatic quality",
            [this] { return edit_settings_.auto_quality; },
            [this, live_bitrate](bool on) {
                edit_settings_.auto_quality = on;
                SaveStreamSetting("auto_quality", on ? "true" : "false", true);
                UpdateRestartNeeded(live_bitrate);
            }));

        restart_rows.push_back(ChoiceRow(
            "artemis_stream.set.quality_preset", "Quality preset",
            {"Automatic", "Ultra LAN", "Balanced", "Low Latency", "Cellular"},
            [this] { return QualityPresetToIndex(edit_settings_.quality_preset); },
            [this, live_bitrate](int idx) {
                const auto preset = IndexToQualityPreset(idx);
                edit_settings_.quality_preset = preset;
                SaveStreamSetting("quality_preset", streaming::ToString(preset), true);
                UpdateRestartNeeded(live_bitrate);
            }));

        restart_rows.push_back(ChoiceRow(
            "artemis_stream.set.resolution", "Resolution", ResolutionLabels(),
            [this] { return ValueIndex(ResolutionValues(), edit_settings_.resolution); },
            [this, live_bitrate](int idx) {
                const auto& vals = ResolutionValues();
                if (idx >= 0 && static_cast<std::size_t>(idx) < vals.size()) {
                    edit_settings_.resolution = vals[static_cast<std::size_t>(idx)];
                    SaveStreamSetting("resolution", edit_settings_.resolution, false);
                    UpdateRestartNeeded(live_bitrate);
                }
            }));

        restart_rows.push_back(ChoiceRow(
            "artemis_stream.set.fps", "Frame rate", FpsLabels(),
            [this] { return ValueIndex(FpsValues(), edit_settings_.fps); },
            [this, live_bitrate](int idx) {
                const auto& vals = FpsValues();
                if (idx >= 0 && static_cast<std::size_t>(idx) < vals.size()) {
                    edit_settings_.fps = vals[static_cast<std::size_t>(idx)];
                    SaveStreamSetting("fps", edit_settings_.fps, false);
                    UpdateRestartNeeded(live_bitrate);
                }
            }));

        restart_rows.push_back(ChoiceRow(
            "artemis_stream.set.codec", "Video codec",
            {"Automatic", "AV1", "HEVC (H.265)", "H.264", "DenWave (4:4:4)"},
            [this] { return CodecToIndex(edit_settings_.codec); },
            [this, live_bitrate](int idx) {
                const auto codec = IndexToCodec(idx);
                edit_settings_.codec = codec;
                SaveStreamSetting("codec", streaming::ToString(codec), false);
                UpdateRestartNeeded(live_bitrate);
            }));

        restart_rows.push_back(ToggleRow(
            "artemis_stream.set.hdr", "HDR10 streaming",
            [this] { return edit_settings_.hdr; },
            [this, live_bitrate](bool on) {
                edit_settings_.hdr = on;
                SaveStreamSetting("hdr", on ? "true" : "false", false);
                UpdateRestartNeeded(live_bitrate);
            }));

        restart_rows.push_back(ToggleRow(
            "artemis_stream.set.virtual_display", "Virtual display",
            [this] { return edit_settings_.virtual_display; },
            [this, live_bitrate](bool on) {
                edit_settings_.virtual_display = on;
                SaveStreamSetting("virtual_display", on ? "true" : "false", false);
                UpdateRestartNeeded(live_bitrate);
            }));

        restart_rows.push_back(ChoiceRow(
            "artemis_stream.set.audio_mode", "Audio channels",
            {"Stereo (2.0)", "Surround 5.1", "Surround 7.1"},
            [this] { return AudioModeToIndex(edit_settings_.audio_mode); },
            [this, live_bitrate](int idx) {
                const auto mode = IndexToAudioMode(idx);
                edit_settings_.audio_mode = mode;
                SaveStreamSetting("audio_mode", streaming::ToString(mode), false);
                UpdateRestartNeeded(live_bitrate);
            }));

        AddMenuRows(list, std::move(restart_rows));
    }

    void ResetFrameStateForRestart() {
#if defined(__ANDROID__)
        const EGLDisplay dpy = eglGetCurrentDisplay();
        if (dpy != EGL_NO_DISPLAY && egl_calls_.DestroyImage) {
            if (active_egl_image_ != EGL_NO_IMAGE_KHR) {
                egl_calls_.DestroyImage(dpy, active_egl_image_);
                active_egl_image_ = EGL_NO_IMAGE_KHR;
            }
            if (prev_egl_image_ != EGL_NO_IMAGE_KHR) {
                egl_calls_.DestroyImage(dpy, prev_egl_image_);
                prev_egl_image_ = EGL_NO_IMAGE_KHR;
            }
        }
#endif
        active_hw_owner_.reset();
        prev_hw_owner_.reset();
        current_frame_ = {};
        uploaded_seq_ = 0;
        frame_dirty_ = false;
        tex_w_ = tex_h_ = 0;
        had_stream_ = false;
        has_first_frame_ = false;
        has_last_gp_ = false;
        last_gp_ = {};
        active_upscaler_tag_.clear();
        active_fingers_.clear();
        touch_router_.Reset();
        hud_history_.Reset();
        hud_width_key_.clear();
        hud_locked_width_ = 0.0f;
        applied_refresh_hz_ = 0;
        CloseRemoteKeyboard(false);
        has_direct_touch_interaction_ = false;
        last_direct_touch_norm_y_ = 0.5f;
        last_handled_focus_seq_ = 0;
        dismissed_focus_seq_ = 0;
        focus_seq_initialized_ = false;
        host_text_state_ = {};
        video_pan_y_ = 0.0f;
    }

    void StartSessionWithCurrentSettings(const streaming::HostProfile& host) {
        active_host_ = host;
        host_name_ = host.name;

        const streaming::StreamSettings cfg_settings = artemis::ReadConsoleStreamSettingsForHost(host_id_);
        active_settings_ = cfg_settings;
        edit_settings_ = cfg_settings;
        settings_need_restart_ = false;
        touch_router_.SetMode(cfg_settings.trackpad_mode);
        upscaler_mode_ = cfg_settings.upscaler;
        sharpness_pct_ = cfg_settings.sharpness;
        if (Svc().input) {
            Svc().input->SetNavFromPads(false);
        }
        wait_release_ = true;

        streaming::StreamSessionConfig cfg;
        cfg.host = host;
        cfg.app_id = app_id_;
        cfg.app_title = app_title_;
        cfg.streaming_dir = artemis::StreamingDir();
        cfg.client_caps = artemis::LocalClientCaps();
        cfg.settings = cfg_settings;
        cfg.on_rumble = [](std::uint16_t ctrl, std::uint16_t low_freq, std::uint16_t high_freq) {
            if (Svc().input) {
                Svc().input->RumblePad(static_cast<int>(ctrl),
                                       static_cast<float>(low_freq) / 65535.0f,
                                       static_cast<float>(high_freq) / 65535.0f, 250);
            }
        };
        if (Svc().window && cfg.client_caps.display_refresh_hz > 0) {
            pal::RequestMainRefresh(*Svc().window, static_cast<float>(cfg.client_caps.display_refresh_hz));
        }
        stream_suspended_ = pal::MainWindowHidden();
        pal::SetStreamKeepAwake(true);
        session_.Start(cfg);
        if (stream_suspended_) {
            session_.SetSuspended(true);
        }
    }

    void RestartStream() {
        const auto host = artemis::FindPairedHost(host_id_);
        const streaming::HostProfile target = host ? *host : active_host_;
        session_.Stop();
        ResetFrameStateForRestart();
        menu_open_ = false;
        menu_view_ = MenuView::Main;
        focus_after_build_.clear();
        StartSessionWithCurrentSettings(target);
        Svc().stage->Toast("Restarting stream...", 2.5f);
        Rebuild();
    }

    void BeginStream() {
        started_ = true;
        host_id_ = Param("host_id");
        app_id_ = std::atoi(Param("app_id").c_str());
        app_title_ = Param("app_title");
        if (app_title_.empty()) {
            app_title_ = "Desktop";
        }

        const auto host = artemis::FindPairedHost(host_id_);
        if (!host) {
            Svc().stage->Toast("Paired PC not found.", 3.5f);
            leaving_ = true;
            GetStage().Pop();
            return;
        }
        if (Svc().settings) {
            show_perf_hud_ = Svc().settings->GetBool("console.pcstream.show_perf_hud", false);
        }
        StartSessionWithCurrentSettings(*host);
    }

    void ReleaseHostGamepad() {
        if (!has_last_gp_ || last_gp_.button_flags == 0) {
            return;
        }
        streaming::GamepadInputState neutral = last_gp_;
        neutral.button_flags = 0;
        neutral.left_trigger = 0;
        neutral.right_trigger = 0;
        neutral.left_stick_x = 0;
        neutral.left_stick_y = 0;
        neutral.right_stick_x = 0;
        neutral.right_stick_y = 0;
        last_gp_ = neutral;
        session_.SendGamepad(neutral);
    }

    void SetMenuOpen(bool open) {
        if (menu_open_ == open) {
            return;
        }
        menu_open_ = open;
        if (Svc().input) {
            Svc().input->SetNavFromPads(open);
        }
        if (open) {
            CloseRemoteKeyboard(false);
            DispatchTouchActions(touch_router_.CancelAllTouches());
            ReleaseHostGamepad();
            menu_view_ = MenuView::Main;
            focus_after_build_ = "artemis_stream.resume";
            active_fingers_.clear();
            touch_router_.Reset();
        } else {
            menu_view_ = MenuView::Main;
            focus_after_build_.clear();
            wait_release_ = true;
        }
        Rebuild();
    }

public:
    void DisconnectAndLeave(const std::string& toast = {}) {
        if (leaving_) {
            return;
        }
        leaving_ = true;
        CloseRemoteKeyboard(false);
        video_pan_y_ = 0.0f;
        session_.Stop();
        pal::SetStreamKeepAwake(false);
        if (Svc().window) {
            pal::RequestMainRefresh(*Svc().window, 0.0f);
        }
        if (Svc().input) {
            Svc().input->SetNavFromPads(true);
        }
        if (!toast.empty()) {
            Svc().stage->Toast(toast, 4.0f);
        }
        if (GetStage().Depth() > 1) {
            GetStage().Pop();
        } else {
            GetStage().Replace("home");
        }
    }

private:
    std::pair<double, double> ToRefCoords(float px, float py) const {
        const float scale = Svc().canvas ? Svc().canvas->Scale() : 1.0f;
        const float lx = px / std::max(0.1f, scale);
        const float ly = py / std::max(0.1f, scale);
        if (touch_router_.Mode() == streaming::TrackpadMode::Off &&
            last_video_rect_.w > 1.0f && last_video_rect_.h > 1.0f &&
            current_frame_.width > 0 && current_frame_.height > 0) {
            const double nx = (lx - last_video_rect_.x) / last_video_rect_.w;
            const double ny = (ly - last_video_rect_.y) / last_video_rect_.h;
            return {std::clamp(nx, 0.0, 1.0) * current_frame_.width,
                    std::clamp(ny, 0.0, 1.0) * current_frame_.height};
        }
        return {static_cast<double>(lx), static_cast<double>(ly)};
    }

    void OpenRemoteKeyboard(bool manual, bool password) {
        if (!pal::GetTextInput().Available()) {
            return;
        }
        pal::TextInputRequest req;
        req.text.clear();
        req.placeholder = "Type on PC";
        req.max_length = 4096;
        req.remote_stream = true;
        req.password = password;
        if (pal::GetTextInput().Begin(req, pal::TextDisplay::Main)) {
            remote_kb_open_ = true;
            remote_kb_manual_ = manual;
            remote_kb_shadow_.clear();
        }
    }

    void CloseRemoteKeyboard(bool record_dismissed) {
        if (record_dismissed && host_text_state_.active) {
            dismissed_focus_seq_ = host_text_state_.focus_seq;
        }
        if (remote_kb_open_) {
            pal::GetTextInput().End();
        }
        remote_kb_open_ = false;
        remote_kb_manual_ = false;
        remote_kb_shadow_.clear();
    }

    void UpdateRemoteKeyboard(const streaming::StreamStats& stats) {
        if (stats.state != streaming::StreamState::Streaming) {
            if (remote_kb_open_) {
                CloseRemoteKeyboard(false);
            }
            return;
        }
        host_text_state_ = session_.LatestTextInputState();
        if (!focus_seq_initialized_) {
            last_handled_focus_seq_ = host_text_state_.focus_seq;
            focus_seq_initialized_ = true;
        }
        if (!pal::GetTextInput().Available()) {
            return;
        }

        if (touch_router_.Mode() == streaming::TrackpadMode::Off && !menu_open_ && !stream_suspended_) {
            if (host_text_state_.active &&
                (host_text_state_.user_triggered || has_direct_touch_interaction_) &&
                host_text_state_.focus_seq != last_handled_focus_seq_ &&
                host_text_state_.focus_seq != dismissed_focus_seq_) {
                last_handled_focus_seq_ = host_text_state_.focus_seq;
                if (!remote_kb_open_) {
                    OpenRemoteKeyboard(false, host_text_state_.is_password);
                } else {
                    remote_kb_manual_ = false;
                    remote_kb_shadow_.clear();
                    pal::GetTextInput().SetText("");
                }
            } else if (!host_text_state_.active && remote_kb_open_ && !remote_kb_manual_) {
                CloseRemoteKeyboard(false);
            }
        } else if (remote_kb_open_ && (menu_open_ || stream_suspended_)) {
            CloseRemoteKeyboard(false);
        }

        if (!remote_kb_open_) {
            return;
        }
        std::vector<pal::TextInputEvent> events;
        pal::GetTextInput().Poll(events);
        for (const auto& ev : events) {
            switch (ev.kind) {
            case pal::TextInputEvent::Kind::Text: {
                const RemoteTextDiff diff = ComputeRemoteTextDiff(remote_kb_shadow_, ev.text);
                for (int i = 0; i < diff.backspaces; ++i) {
                    session_.SendKeyTap(0x08u);
                }
                if (!diff.insert_utf8.empty()) {
                    session_.SendUtf8Text(diff.insert_utf8);
                }
                remote_kb_shadow_ = ev.text;
                if (remote_kb_shadow_.size() > 1024) {
                    remote_kb_shadow_.clear();
                    pal::GetTextInput().SetText("");
                }
                break;
            }
            case pal::TextInputEvent::Kind::Key:
                if (ev.key > 0 && ev.key <= 0xFFFF) {
                    session_.SendKeyTap(static_cast<std::uint16_t>(ev.key));
                }
                break;
            case pal::TextInputEvent::Kind::Done:
                session_.SendKeyTap(0x0Du);
                remote_kb_shadow_.clear();
                pal::GetTextInput().SetText("");
                break;
            case pal::TextInputEvent::Kind::Hidden:
            case pal::TextInputEvent::Kind::Cancel:
                CloseRemoteKeyboard(true);
                return;
            case pal::TextInputEvent::Kind::Shown:
                break;
            }
        }
    }

    void DispatchTouchActions(const std::vector<streaming::RoutedInputAction>& actions) {
        for (const auto& a : actions) {
            if (!a.packet.empty()) {
                session_.SendInputPacket(a.packet);
            }
        }
    }

    void FeedGamepad() {
        const input::System& input = *Svc().input;
        input::PadState merged = input.KeyboardPad();
        const input::PadState& p0 = input.Pad(0);
        if (p0.connected) {
            merged.buttons |= p0.buttons;
            merged.lx = std::abs(p0.lx) > std::abs(merged.lx) ? p0.lx : merged.lx;
            merged.ly = std::abs(p0.ly) > std::abs(merged.ly) ? p0.ly : merged.ly;
            merged.rx = std::abs(p0.rx) > std::abs(merged.rx) ? p0.rx : merged.rx;
            merged.ry = std::abs(p0.ry) > std::abs(merged.ry) ? p0.ry : merged.ry;
            merged.lt = std::max(merged.lt, p0.lt);
            merged.rt = std::max(merged.rt, p0.rt);
        }

        constexpr std::uint32_t kGuideBit = 1u << static_cast<std::uint32_t>(input::PadButton::Guide);

        const bool chord = merged.Down(input::PadButton::Start) && merged.Down(input::PadButton::Select);
        const bool guide = merged.Down(input::PadButton::Guide);

        const bool chord_pressed = chord && !prev_chord_;
        const bool guide_pressed = guide && !prev_guide_;
        prev_chord_ = chord;
        prev_guide_ = guide;

        if (!wait_release_ && (chord_pressed || guide_pressed)) {
            SetMenuOpen(true);
            return;
        }

        if (wait_release_) {
            if ((merged.buttons & ~kGuideBit) != 0) {
                merged.buttons = 0;
            } else {
                wait_release_ = false;
            }
        }
        merged.buttons &= ~kGuideBit;

        streaming::GamepadInputState gp;
        gp.controller_number = 0;
        gp.active_gamepad_mask = 1;
        gp.button_flags = MapPadButtonsToMoonlight(merged);
        gp.left_trigger = TriggerToUint8(merged.lt);
        gp.right_trigger = TriggerToUint8(merged.rt);
        gp.left_stick_x = AxisToInt16(merged.lx);
        gp.left_stick_y = AxisToInt16(-merged.ly);
        gp.right_stick_x = AxisToInt16(merged.rx);
        gp.right_stick_y = AxisToInt16(-merged.ry);

        const bool changed = !has_last_gp_ ||
                             gp.button_flags != last_gp_.button_flags ||
                             gp.left_trigger != last_gp_.left_trigger ||
                             gp.right_trigger != last_gp_.right_trigger ||
                             gp.left_stick_x != last_gp_.left_stick_x ||
                             gp.left_stick_y != last_gp_.left_stick_y ||
                             gp.right_stick_x != last_gp_.right_stick_x ||
                             gp.right_stick_y != last_gp_.right_stick_y;
        if (changed) {
            last_gp_ = gp;
            has_last_gp_ = true;
            session_.SendGamepad(gp);
        }
    }

    bool EnsureGlReady(gfx::Device& device) {
        if (program_ != 0) {
            return true;
        }
        program_ = device.CreateProgram(kYuvVertexShader, kYuvFragmentShader, {"a_pos", "a_uv"});
        if (!program_) {
            return false;
        }
        u_view_ = gl::GetUniformLocation(program_, "u_view");
        u_tex_y_ = gl::GetUniformLocation(program_, "u_tex_y");
        u_tex_uv_ = gl::GetUniformLocation(program_, "u_tex_uv");
        u_tex_u_ = gl::GetUniformLocation(program_, "u_tex_u");
        u_tex_v_ = gl::GetUniformLocation(program_, "u_tex_v");
        u_is_nv12_ = gl::GetUniformLocation(program_, "u_is_nv12");

        rgba_program_ = device.CreateProgram(kYuvVertexShader, kRgbaFragmentShader, {"a_pos", "a_uv"});
        if (rgba_program_) {
            u_rgba_view_ = gl::GetUniformLocation(rgba_program_, "u_view");
            u_tex_rgba_ = gl::GetUniformLocation(rgba_program_, "u_tex_rgba");
        }

        fsr_easu_program_ = device.CreateProgram(kFullscreenNdcVs, kFsr1EasuFs, {"a_pos", "a_uv"});
        if (fsr_easu_program_) {
            u_easu_tex_ = gl::GetUniformLocation(fsr_easu_program_, "u_tex");
            u_easu_src_size_ = gl::GetUniformLocation(fsr_easu_program_, "u_src_size");
            u_easu_inv_src_size_ = gl::GetUniformLocation(fsr_easu_program_, "u_inv_src_size");
        }
        fsr_rcas_program_ = device.CreateProgram(kYuvVertexShader, kFsr1RcasFs, {"a_pos", "a_uv"});
        if (fsr_rcas_program_) {
            u_rcas_view_ = gl::GetUniformLocation(fsr_rcas_program_, "u_view");
            u_rcas_tex_ = gl::GetUniformLocation(fsr_rcas_program_, "u_tex");
            u_rcas_inv_size_ = gl::GetUniformLocation(fsr_rcas_program_, "u_inv_size");
            u_rcas_sharpness_ = gl::GetUniformLocation(fsr_rcas_program_, "u_sharpness");
        }
        neural_feat1_program_ = device.CreateProgram(kFullscreenNdcVs, kNeuralFeat1Fs, {"a_pos", "a_uv"});
        if (neural_feat1_program_) {
            u_n1_tex_ = gl::GetUniformLocation(neural_feat1_program_, "u_tex");
            u_n1_inv_src_size_ = gl::GetUniformLocation(neural_feat1_program_, "u_inv_src_size");
        }
        neural_subpix_program_ = device.CreateProgram(kFullscreenNdcVs, kNeuralSubpixFs, {"a_pos", "a_uv"});
        if (neural_subpix_program_) {
            u_n2_feat_ = gl::GetUniformLocation(neural_subpix_program_, "u_feat");
            u_n2_inv_src_size_ = gl::GetUniformLocation(neural_subpix_program_, "u_inv_src_size");
        }
        neural_synth_program_ = device.CreateProgram(kFullscreenNdcVs, kNeuralSynthFs, {"a_pos", "a_uv"});
        if (neural_synth_program_) {
            u_n3_tex_ = gl::GetUniformLocation(neural_synth_program_, "u_tex");
            u_n3_subpix_ = gl::GetUniformLocation(neural_synth_program_, "u_subpix");
            u_n3_src_size_ = gl::GetUniformLocation(neural_synth_program_, "u_src_size");
            u_n3_inv_src_size_ = gl::GetUniformLocation(neural_synth_program_, "u_inv_src_size");
        }

        gl::GenVertexArrays(1, &vao_);
        gl::GenBuffers(1, &vbo_);
        gl::BindVertexArray(vao_);
        gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
        gl::EnableVertexAttribArray(0);
        gl::VertexAttribPointer(0, 2, gl::FLOAT, gl::FALSE_, 4 * sizeof(float), nullptr);
        gl::EnableVertexAttribArray(1);
        gl::VertexAttribPointer(1, 2, gl::FLOAT, gl::FALSE_, 4 * sizeof(float),
                                reinterpret_cast<const void*>(2 * sizeof(float)));
        gl::BindVertexArray(0);

        gl::GenTextures(1, &tex_y_);
        gl::GenTextures(1, &tex_uv_);
        gl::GenTextures(1, &tex_u_);
        gl::GenTextures(1, &tex_v_);
        gl::GenTextures(1, &tex_rgba_);
        auto setup_tex = [](gl::UInt tid) {
            gl::BindTexture(gl::TEXTURE_2D, tid);
            gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<gl::Int>(gl::LINEAR));
            gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<gl::Int>(gl::LINEAR));
            gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<gl::Int>(gl::CLAMP_TO_EDGE));
            gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<gl::Int>(gl::CLAMP_TO_EDGE));
        };
        setup_tex(tex_y_);
        setup_tex(tex_uv_);
        setup_tex(tex_u_);
        setup_tex(tex_v_);
        setup_tex(tex_rgba_);
#if defined(__ANDROID__)
        if (egl_calls_.EnsureLoaded()) {
            ext_program_ = CompileExternalOesProgram();
            if (ext_program_) {
                u_ext_view_ = gl::GetUniformLocation(ext_program_, "u_view");
                u_tex_ext_ = gl::GetUniformLocation(ext_program_, "u_tex_ext");
                gl::GenTextures(1, &tex_ext_);
                gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, tex_ext_);
                gl::TexParameteri(GL_TEXTURE_EXTERNAL_OES_ENUM, gl::TEXTURE_MIN_FILTER,
                                  static_cast<gl::Int>(gl::LINEAR));
                gl::TexParameteri(GL_TEXTURE_EXTERNAL_OES_ENUM, gl::TEXTURE_MAG_FILTER,
                                  static_cast<gl::Int>(gl::LINEAR));
                gl::TexParameteri(GL_TEXTURE_EXTERNAL_OES_ENUM, gl::TEXTURE_WRAP_S,
                                  static_cast<gl::Int>(gl::CLAMP_TO_EDGE));
                gl::TexParameteri(GL_TEXTURE_EXTERNAL_OES_ENUM, gl::TEXTURE_WRAP_T,
                                  static_cast<gl::Int>(gl::CLAMP_TO_EDGE));
                gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, 0);
            }
        }
#endif
        return true;
    }

    void DestroyGlResources() {
        if (!Svc().device) {
            return;
        }
#if defined(__ANDROID__)
        const EGLDisplay dpy = eglGetCurrentDisplay();
        if (dpy != EGL_NO_DISPLAY && egl_calls_.DestroyImage) {
            if (active_egl_image_ != EGL_NO_IMAGE_KHR) {
                egl_calls_.DestroyImage(dpy, active_egl_image_);
                active_egl_image_ = EGL_NO_IMAGE_KHR;
            }
            if (prev_egl_image_ != EGL_NO_IMAGE_KHR) {
                egl_calls_.DestroyImage(dpy, prev_egl_image_);
                prev_egl_image_ = EGL_NO_IMAGE_KHR;
            }
        }
        if (tex_ext_) gl::DeleteTextures(1, &tex_ext_);
        if (ext_program_) gl::DeleteProgram(ext_program_);
        tex_ext_ = ext_program_ = 0;
#endif
        active_hw_owner_.reset();
        prev_hw_owner_.reset();
        current_frame_ = {};
        if (tex_y_) gl::DeleteTextures(1, &tex_y_);
        if (tex_uv_) gl::DeleteTextures(1, &tex_uv_);
        if (tex_u_) gl::DeleteTextures(1, &tex_u_);
        if (tex_v_) gl::DeleteTextures(1, &tex_v_);
        if (tex_rgba_) gl::DeleteTextures(1, &tex_rgba_);
        if (vbo_) gl::DeleteBuffers(1, &vbo_);
        if (vao_) gl::DeleteVertexArrays(1, &vao_);
        if (program_) gl::DeleteProgram(program_);
        if (rgba_program_) gl::DeleteProgram(rgba_program_);
        if (fsr_easu_program_) gl::DeleteProgram(fsr_easu_program_);
        if (fsr_rcas_program_) gl::DeleteProgram(fsr_rcas_program_);
        if (neural_feat1_program_) gl::DeleteProgram(neural_feat1_program_);
        if (neural_subpix_program_) gl::DeleteProgram(neural_subpix_program_);
        if (neural_synth_program_) gl::DeleteProgram(neural_synth_program_);
        DestroyUpscaleTargets();
        tex_y_ = tex_uv_ = tex_u_ = tex_v_ = tex_rgba_ = vbo_ = vao_ = program_ = rgba_program_ = 0;
        fsr_easu_program_ = fsr_rcas_program_ = 0;
        neural_feat1_program_ = neural_subpix_program_ = neural_synth_program_ = 0;
    }

    static bool EnsureFboTarget(gl::UInt& fbo, gl::UInt& tex, int& cur_w, int& cur_h, int w, int h) {
        if (w <= 0 || h <= 0) {
            return false;
        }
        if (fbo && tex && cur_w == w && cur_h == h) {
            return true;
        }
        if (!tex) {
            gl::GenTextures(1, &tex);
        }
        if (!fbo) {
            gl::GenFramebuffers(1, &fbo);
        }
        gl::BindTexture(gl::TEXTURE_2D, tex);
        gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<gl::Int>(gl::LINEAR));
        gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<gl::Int>(gl::LINEAR));
        gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<gl::Int>(gl::CLAMP_TO_EDGE));
        gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<gl::Int>(gl::CLAMP_TO_EDGE));
        gl::TexImage2D(gl::TEXTURE_2D, 0, static_cast<gl::Int>(gl::RGBA8), w, h, 0,
                       gl::RGBA, gl::UNSIGNED_BYTE, nullptr);
        gl::BindFramebuffer(gl::FRAMEBUFFER, fbo);
        gl::FramebufferTexture2D(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::TEXTURE_2D, tex, 0);
        const bool ok = (gl::CheckFramebufferStatus(gl::FRAMEBUFFER) == gl::FRAMEBUFFER_COMPLETE);
        cur_w = ok ? w : 0;
        cur_h = ok ? h : 0;
        return ok;
    }

    void DestroyUpscaleTargets() {
        auto drop = [](gl::UInt& fbo, gl::UInt& tex, int& w, int& h) {
            if (fbo) gl::DeleteFramebuffers(1, &fbo);
            if (tex) gl::DeleteTextures(1, &tex);
            fbo = tex = 0;
            w = h = 0;
        };
        drop(fbo_src_, tex_src_rgb_, fbo_src_w_, fbo_src_h_);
        drop(fbo_feat1_, tex_feat1_, fbo_feat1_w_, fbo_feat1_h_);
        drop(fbo_feat2_, tex_feat2_, fbo_feat2_w_, fbo_feat2_h_);
        drop(fbo_up_, tex_up_, fbo_up_w_, fbo_up_h_);
    }

    void UploadPlanesIfDirty() {
        if (!frame_dirty_) {
            return;
        }
        frame_dirty_ = false;
        const int w = current_frame_.width;
        const int h = current_frame_.height;

        if (current_frame_.format == pal::media::VideoPixelFormat::HardwareBuffer) {
#if defined(__ANDROID__)
            const EGLDisplay dpy = eglGetCurrentDisplay();
            if (dpy != EGL_NO_DISPLAY && tex_ext_ && ext_program_ && egl_calls_.available &&
                current_frame_.hw.native_handle && current_frame_.hw.owner) {
                const int fence_fd = current_frame_.hw.owner->TakeAcquireFenceFd();
                if (fence_fd >= 0) {
                    if (egl_calls_.CreateSync && egl_calls_.WaitSync && egl_calls_.DestroySync) {
                        const EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence_fd, EGL_NONE};
                        EGLSyncKHR sync = egl_calls_.CreateSync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
                        if (sync != EGL_NO_SYNC_KHR) {
                            egl_calls_.WaitSync(dpy, sync, 0);
                            egl_calls_.DestroySync(dpy, sync);
                        } else {
                            close(fence_fd);
                        }
                    } else {
                        close(fence_fd);
                    }
                }
                auto* ahb = static_cast<AHardwareBuffer*>(current_frame_.hw.native_handle);
                EGLClientBuffer client = egl_calls_.GetNativeClientBuffer(ahb);
                if (client) {
                    const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
                    EGLImageKHR new_img =
                        egl_calls_.CreateImage(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, attrs);
                    if (new_img != EGL_NO_IMAGE_KHR) {
                        gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, tex_ext_);
                        egl_calls_.ImageTargetTexture2D(GL_TEXTURE_EXTERNAL_OES_ENUM, new_img);
                        gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, 0);
                        if (prev_egl_image_ != EGL_NO_IMAGE_KHR) {
                            egl_calls_.DestroyImage(dpy, prev_egl_image_);
                        }
                        prev_egl_image_ = active_egl_image_;
                        active_egl_image_ = new_img;
                        prev_hw_owner_ = active_hw_owner_;
                        active_hw_owner_ = current_frame_.hw.owner;
                    }
                }
            }
#endif
            tex_w_ = w;
            tex_h_ = h;
            tex_fmt_ = current_frame_.format;
            return;
        }

        if (current_frame_.format == pal::media::VideoPixelFormat::Rgba8) {
            const bool realloc = (tex_w_ != w || tex_h_ != h || tex_fmt_ != current_frame_.format);
            gl::PixelStorei(gl::UNPACK_ALIGNMENT, 1);
            gl::PixelStorei(gl::UNPACK_ROW_LENGTH, 0);
            gl::BindTexture(gl::TEXTURE_2D, tex_rgba_);
            if (realloc) {
                gl::TexImage2D(gl::TEXTURE_2D, 0, static_cast<gl::Int>(gl::RGBA8), w, h, 0,
                               gl::RGBA, gl::UNSIGNED_BYTE, current_frame_.rgba_plane.data());
            } else {
                gl::TexSubImage2D(gl::TEXTURE_2D, 0, 0, 0, w, h, gl::RGBA, gl::UNSIGNED_BYTE,
                                  current_frame_.rgba_plane.data());
            }
            tex_w_ = w;
            tex_h_ = h;
            tex_fmt_ = current_frame_.format;
            return;
        }

        const int half_w = std::max(1, w / 2);
        const int half_h = std::max(1, h / 2);
        const bool realloc = (tex_w_ != w || tex_h_ != h || tex_fmt_ != current_frame_.format);

        gl::PixelStorei(gl::UNPACK_ALIGNMENT, 1);

        // Y plane
        gl::BindTexture(gl::TEXTURE_2D, tex_y_);
        if (current_frame_.y_stride > w) {
            gl::PixelStorei(gl::UNPACK_ROW_LENGTH, current_frame_.y_stride);
        }
        if (realloc) {
            gl::TexImage2D(gl::TEXTURE_2D, 0, static_cast<gl::Int>(gl::R8), w, h, 0,
                           gl::RED, gl::UNSIGNED_BYTE, current_frame_.y_plane.data());
        } else {
            gl::TexSubImage2D(gl::TEXTURE_2D, 0, 0, 0, w, h, gl::RED, gl::UNSIGNED_BYTE,
                              current_frame_.y_plane.data());
        }
        gl::PixelStorei(gl::UNPACK_ROW_LENGTH, 0);

        if (current_frame_.format == pal::media::VideoPixelFormat::Nv12) {
            gl::BindTexture(gl::TEXTURE_2D, tex_uv_);
            if (current_frame_.uv_stride > w && (current_frame_.uv_stride % 2) == 0) {
                gl::PixelStorei(gl::UNPACK_ROW_LENGTH, current_frame_.uv_stride / 2);
            }
            if (realloc) {
                gl::TexImage2D(gl::TEXTURE_2D, 0, static_cast<gl::Int>(GL_RG8_FMT), half_w, half_h,
                               0, GL_RG_FMT, gl::UNSIGNED_BYTE, current_frame_.uv_plane.data());
            } else {
                gl::TexSubImage2D(gl::TEXTURE_2D, 0, 0, 0, half_w, half_h, GL_RG_FMT,
                                  gl::UNSIGNED_BYTE, current_frame_.uv_plane.data());
            }
            gl::PixelStorei(gl::UNPACK_ROW_LENGTH, 0);
        } else {
            auto upload_chroma = [&](gl::UInt tid, const std::vector<std::uint8_t>& plane) {
                gl::BindTexture(gl::TEXTURE_2D, tid);
                if (current_frame_.uv_stride > half_w) {
                    gl::PixelStorei(gl::UNPACK_ROW_LENGTH, current_frame_.uv_stride);
                }
                if (realloc) {
                    gl::TexImage2D(gl::TEXTURE_2D, 0, static_cast<gl::Int>(gl::R8), half_w, half_h,
                                   0, gl::RED, gl::UNSIGNED_BYTE, plane.data());
                } else {
                    gl::TexSubImage2D(gl::TEXTURE_2D, 0, 0, 0, half_w, half_h, gl::RED,
                                      gl::UNSIGNED_BYTE, plane.data());
                }
                gl::PixelStorei(gl::UNPACK_ROW_LENGTH, 0);
            };
            upload_chroma(tex_u_, current_frame_.u_plane);
            upload_chroma(tex_v_, current_frame_.v_plane);
        }

        tex_w_ = w;
        tex_h_ = h;
        tex_fmt_ = current_frame_.format;
    }

    void DrawVideoFrame(gfx::Canvas& canvas, const gfx::Rect& dst) {
        canvas.Flush();
        if (!EnsureGlReady(canvas.GetDevice())) {
            canvas.RestoreState();
            return;
        }
        UploadPlanesIfDirty();

        const float s = canvas.Scale();
        const float vw = canvas.Width() * s;
        const float vh = canvas.Height() * s;
        const float x0 = dst.x * s, y0 = dst.y * s;
        const float x1 = dst.Right() * s, y1 = dst.Bottom() * s;
        float u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
        if (current_frame_.format == pal::media::VideoPixelFormat::HardwareBuffer &&
            current_frame_.hw.buffer_width > 0 && current_frame_.hw.buffer_height > 0 &&
            current_frame_.hw.crop_right > current_frame_.hw.crop_left &&
            current_frame_.hw.crop_bottom > current_frame_.hw.crop_top) {
            const float bw = static_cast<float>(current_frame_.hw.buffer_width);
            const float bh = static_cast<float>(current_frame_.hw.buffer_height);
            u0 = static_cast<float>(current_frame_.hw.crop_left) / bw;
            v0 = static_cast<float>(current_frame_.hw.crop_top) / bh;
            u1 = static_cast<float>(current_frame_.hw.crop_right) / bw;
            v1 = static_cast<float>(current_frame_.hw.crop_bottom) / bh;
        }
        const float verts[16] = {
            x0, y0, u0, v0,
            x1, y0, u1, v0,
            x0, y1, u0, v1,
            x1, y1, u1, v1,
        };

        gl::Disable(gl::BLEND);
        gl::Disable(gl::SCISSOR_TEST);

        const int src_w = current_frame_.width;
        const int src_h = current_frame_.height;
        const int dst_px_w = std::max(1, static_cast<int>(std::lround(dst.w * s)));
        const int dst_px_h = std::max(1, static_cast<int>(std::lround(dst.h * s)));
        const bool is_upscaling = (src_w < dst_px_w - 8) || (src_h < dst_px_h - 8);
        last_is_upscaling_ = is_upscaling;

        streaming::UpscalerMode eff_up = upscaler_mode_;
        if (eff_up == streaming::UpscalerMode::Auto) {
            eff_up = is_upscaling ? streaming::UpscalerMode::Fsr1Sharp : streaming::UpscalerMode::Off;
        }
        const int eff_sharp_pct =
            sharpness_pct_ >= 0 ? std::clamp(sharpness_pct_, 0, 100)
                                : DefaultSharpnessPct(eff_up, is_upscaling);
        const float user_rcas_sharpness = (static_cast<float>(eff_sharp_pct) / 100.0f) * 1.20f;
        const bool can_rcas = (fsr_rcas_program_ != 0);
        const bool can_fsr = (fsr_easu_program_ != 0 && can_rcas);
        const bool can_neural =
            (neural_feat1_program_ != 0 && neural_subpix_program_ != 0 && neural_synth_program_ != 0 &&
             can_rcas);
        const bool want_upscale =
            (eff_up == streaming::UpscalerMode::Fsr1Sharp && can_fsr) ||
            (eff_up == streaming::UpscalerMode::Fsr1Smooth && can_fsr) ||
            (eff_up == streaming::UpscalerMode::Neural && can_neural);
        const bool want_post = want_upscale || (eff_sharp_pct > 0 && can_rcas);

        active_upscaler_tag_.clear();

        if (want_post && src_w > 0 && src_h > 0) {
            gl::Int prev_fbo = 0;
            gl::GetIntegerv(gl::FRAMEBUFFER_BINDING, &prev_fbo);

            // Step 0: Obtain a standard GL_TEXTURE_2D RGB source texture (Rgba8 uses tex_rgba_ directly).
            gl::UInt src_rgb_tex = 0;
            if (current_frame_.format == pal::media::VideoPixelFormat::Rgba8 && tex_rgba_) {
                src_rgb_tex = tex_rgba_;
            } else if (EnsureFboTarget(fbo_src_, tex_src_rgb_, fbo_src_w_, fbo_src_h_, src_w, src_h)) {
                gl::BindFramebuffer(gl::FRAMEBUFFER, fbo_src_);
                gl::Viewport(0, 0, src_w, src_h);
                // Invert y in kYuvVertexShader so FBO row 0 (v=0) receives top-of-frame (v0).
                const float fbo_src_verts[16] = {
                    0.0f, static_cast<float>(src_h), u0, v0,
                    static_cast<float>(src_w), static_cast<float>(src_h), u1, v0,
                    0.0f, 0.0f, u0, v1,
                    static_cast<float>(src_w), 0.0f, u1, v1,
                };
                bool drew_src = false;
                if (current_frame_.format == pal::media::VideoPixelFormat::HardwareBuffer) {
#if defined(__ANDROID__)
                    if (ext_program_ && tex_ext_ && active_egl_image_ != EGL_NO_IMAGE_KHR) {
                        gl::UseProgram(ext_program_);
                        gl::Uniform2f(u_ext_view_, static_cast<float>(src_w), static_cast<float>(src_h));
                        gl::Uniform1i(u_tex_ext_, 0);
                        gl::ActiveTexture(gl::TEXTURE0);
                        gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, tex_ext_);
                        gl::BindVertexArray(vao_);
                        gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
                        gl::BufferData(gl::ARRAY_BUFFER, sizeof(fbo_src_verts), fbo_src_verts, gl::STREAM_DRAW);
                        gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);
                        gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, 0);
                        drew_src = true;
                    }
#endif
                } else {
                    gl::UseProgram(program_);
                    gl::Uniform2f(u_view_, static_cast<float>(src_w), static_cast<float>(src_h));
                    gl::Uniform1i(u_tex_y_, 0);
                    gl::Uniform1i(u_tex_uv_, 1);
                    gl::Uniform1i(u_tex_u_, 2);
                    gl::Uniform1i(u_tex_v_, 3);
                    gl::Uniform1i(u_is_nv12_,
                                  current_frame_.format == pal::media::VideoPixelFormat::Nv12 ? 1 : 0);
                    gl::ActiveTexture(gl::TEXTURE0);
                    gl::BindTexture(gl::TEXTURE_2D, tex_y_);
                    gl::ActiveTexture(gl::TEXTURE0 + 1);
                    gl::BindTexture(gl::TEXTURE_2D, tex_uv_);
                    gl::ActiveTexture(gl::TEXTURE0 + 2);
                    gl::BindTexture(gl::TEXTURE_2D, tex_u_);
                    gl::ActiveTexture(gl::TEXTURE0 + 3);
                    gl::BindTexture(gl::TEXTURE_2D, tex_v_);
                    gl::BindVertexArray(vao_);
                    gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
                    gl::BufferData(gl::ARRAY_BUFFER, sizeof(fbo_src_verts), fbo_src_verts, gl::STREAM_DRAW);
                    gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);
                    gl::ActiveTexture(gl::TEXTURE0);
                    drew_src = true;
                }
                if (drew_src) {
                    src_rgb_tex = tex_src_rgb_;
                }
            }

            if (src_rgb_tex != 0) {
                static constexpr float kNdcQuad[16] = {
                    -1.0f, -1.0f, 0.0f, 0.0f,
                     1.0f, -1.0f, 1.0f, 0.0f,
                    -1.0f,  1.0f, 0.0f, 1.0f,
                     1.0f,  1.0f, 1.0f, 1.0f,
                };
                const float inv_sw = 1.0f / static_cast<float>(src_w);
                const float inv_sh = 1.0f / static_cast<float>(src_h);
                gl::UInt rcas_input_tex = 0;
                int rcas_w = dst_px_w;
                int rcas_h = dst_px_h;
                float rcas_sharpness = 0.90f;

                if (eff_up == streaming::UpscalerMode::Neural && can_neural &&
                    EnsureFboTarget(fbo_feat1_, tex_feat1_, fbo_feat1_w_, fbo_feat1_h_, src_w, src_h) &&
                    EnsureFboTarget(fbo_feat2_, tex_feat2_, fbo_feat2_w_, fbo_feat2_h_, src_w, src_h) &&
                    EnsureFboTarget(fbo_up_, tex_up_, fbo_up_w_, fbo_up_h_, dst_px_w, dst_px_h)) {
                    gl::BindVertexArray(vao_);
                    gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
                    gl::BufferData(gl::ARRAY_BUFFER, sizeof(kNdcQuad), kNdcQuad, gl::STREAM_DRAW);

                    // Neural Pass 1 (source res): 3x3 oriented feature extractor.
                    gl::BindFramebuffer(gl::FRAMEBUFFER, fbo_feat1_);
                    gl::Viewport(0, 0, src_w, src_h);
                    gl::UseProgram(neural_feat1_program_);
                    gl::Uniform1i(u_n1_tex_, 0);
                    gl::Uniform2f(u_n1_inv_src_size_, inv_sw, inv_sh);
                    gl::ActiveTexture(gl::TEXTURE0);
                    gl::BindTexture(gl::TEXTURE_2D, src_rgb_tex);
                    gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);

                    // Neural Pass 2 (source res): 3x3 sub-pixel residual predictor.
                    gl::BindFramebuffer(gl::FRAMEBUFFER, fbo_feat2_);
                    gl::Viewport(0, 0, src_w, src_h);
                    gl::UseProgram(neural_subpix_program_);
                    gl::Uniform1i(u_n2_feat_, 0);
                    gl::Uniform2f(u_n2_inv_src_size_, inv_sw, inv_sh);
                    gl::ActiveTexture(gl::TEXTURE0);
                    gl::BindTexture(gl::TEXTURE_2D, tex_feat1_);
                    gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);

                    // Neural Pass 3 (output res): Catmull-Rom + sub-pixel residual synthesis with 3x3 clamp.
                    gl::BindFramebuffer(gl::FRAMEBUFFER, fbo_up_);
                    gl::Viewport(0, 0, dst_px_w, dst_px_h);
                    gl::UseProgram(neural_synth_program_);
                    gl::Uniform1i(u_n3_tex_, 0);
                    gl::Uniform1i(u_n3_subpix_, 1);
                    gl::Uniform2f(u_n3_src_size_, static_cast<float>(src_w), static_cast<float>(src_h));
                    gl::Uniform2f(u_n3_inv_src_size_, inv_sw, inv_sh);
                    gl::ActiveTexture(gl::TEXTURE0);
                    gl::BindTexture(gl::TEXTURE_2D, src_rgb_tex);
                    gl::ActiveTexture(gl::TEXTURE0 + 1);
                    gl::BindTexture(gl::TEXTURE_2D, tex_feat2_);
                    gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);
                    gl::ActiveTexture(gl::TEXTURE0);

                    rcas_input_tex = tex_up_;
                    rcas_sharpness = user_rcas_sharpness;
                    active_upscaler_tag_ = "CNN";
                } else if (want_upscale && is_upscaling &&
                           EnsureFboTarget(fbo_up_, tex_up_, fbo_up_w_, fbo_up_h_, dst_px_w, dst_px_h)) {
                    // FSR 1 Pass 1 (output res): EASU 12-tap edge-adaptive upsample.
                    gl::BindFramebuffer(gl::FRAMEBUFFER, fbo_up_);
                    gl::Viewport(0, 0, dst_px_w, dst_px_h);
                    gl::UseProgram(fsr_easu_program_);
                    gl::Uniform1i(u_easu_tex_, 0);
                    gl::Uniform2f(u_easu_src_size_, static_cast<float>(src_w), static_cast<float>(src_h));
                    gl::Uniform2f(u_easu_inv_src_size_, inv_sw, inv_sh);
                    gl::ActiveTexture(gl::TEXTURE0);
                    gl::BindTexture(gl::TEXTURE_2D, src_rgb_tex);
                    gl::BindVertexArray(vao_);
                    gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
                    gl::BufferData(gl::ARRAY_BUFFER, sizeof(kNdcQuad), kNdcQuad, gl::STREAM_DRAW);
                    gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);

                    rcas_input_tex = tex_up_;
                    rcas_sharpness = user_rcas_sharpness;
                    active_upscaler_tag_ =
                        (eff_up == streaming::UpscalerMode::Fsr1Smooth) ? "FSR1-Smooth" : "FSR1";
                } else {
                    // Native resolution (or Upscaler Off with sharpening > 0): run RCAS directly.
                    rcas_input_tex = src_rgb_tex;
                    rcas_w = src_w;
                    rcas_h = src_h;
                    rcas_sharpness = user_rcas_sharpness;
                    active_upscaler_tag_ = "RCAS";
                }

                if (rcas_input_tex != 0) {
                    const float screen_verts[16] = {
                        x0, y0, 0.0f, 0.0f,
                        x1, y0, 1.0f, 0.0f,
                        x0, y1, 0.0f, 1.0f,
                        x1, y1, 1.0f, 1.0f,
                    };
                    gl::BindFramebuffer(gl::FRAMEBUFFER, static_cast<gl::UInt>(prev_fbo));
                    gl::Viewport(0, 0, static_cast<gl::Sizei>(vw), static_cast<gl::Sizei>(vh));
                    gl::UseProgram(fsr_rcas_program_);
                    gl::Uniform2f(u_rcas_view_, vw, vh);
                    gl::Uniform1i(u_rcas_tex_, 0);
                    gl::Uniform2f(u_rcas_inv_size_, 1.0f / static_cast<float>(rcas_w),
                                  1.0f / static_cast<float>(rcas_h));
                    gl::Uniform1f(u_rcas_sharpness_, rcas_sharpness);
                    gl::ActiveTexture(gl::TEXTURE0);
                    gl::BindTexture(gl::TEXTURE_2D, rcas_input_tex);
                    gl::BindVertexArray(vao_);
                    gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
                    gl::BufferData(gl::ARRAY_BUFFER, sizeof(screen_verts), screen_verts, gl::STREAM_DRAW);
                    gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);
                    gl::BindVertexArray(0);
                    canvas.RestoreState();
                    return;
                }
            }
            gl::BindFramebuffer(gl::FRAMEBUFFER, static_cast<gl::UInt>(prev_fbo));
            gl::Viewport(0, 0, static_cast<gl::Sizei>(vw), static_cast<gl::Sizei>(vh));
        }

        if (current_frame_.format == pal::media::VideoPixelFormat::HardwareBuffer) {
#if defined(__ANDROID__)
            if (ext_program_ && tex_ext_ && active_egl_image_ != EGL_NO_IMAGE_KHR) {
                gl::UseProgram(ext_program_);
                gl::Uniform2f(u_ext_view_, vw, vh);
                gl::Uniform1i(u_tex_ext_, 0);
                gl::ActiveTexture(gl::TEXTURE0);
                gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, tex_ext_);
                gl::BindVertexArray(vao_);
                gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
                gl::BufferData(gl::ARRAY_BUFFER, sizeof(verts), verts, gl::STREAM_DRAW);
                gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);
                gl::BindTexture(GL_TEXTURE_EXTERNAL_OES_ENUM, 0);
                gl::BindVertexArray(0);
            }
#endif
            canvas.RestoreState();
            return;
        }

        if (current_frame_.format == pal::media::VideoPixelFormat::Rgba8 && rgba_program_) {
            gl::UseProgram(rgba_program_);
            gl::Uniform2f(u_rgba_view_, vw, vh);
            gl::Uniform1i(u_tex_rgba_, 0);
            gl::ActiveTexture(gl::TEXTURE0);
            gl::BindTexture(gl::TEXTURE_2D, tex_rgba_);
            gl::BindVertexArray(vao_);
            gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
            gl::BufferData(gl::ARRAY_BUFFER, sizeof(verts), verts, gl::STREAM_DRAW);
            gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);
            gl::BindVertexArray(0);
            canvas.RestoreState();
            return;
        }

        gl::UseProgram(program_);
        gl::Uniform2f(u_view_, vw, vh);
        gl::Uniform1i(u_tex_y_, 0);
        gl::Uniform1i(u_tex_uv_, 1);
        gl::Uniform1i(u_tex_u_, 2);
        gl::Uniform1i(u_tex_v_, 3);
        gl::Uniform1i(u_is_nv12_,
                      current_frame_.format == pal::media::VideoPixelFormat::Nv12 ? 1 : 0);

        gl::ActiveTexture(gl::TEXTURE0);
        gl::BindTexture(gl::TEXTURE_2D, tex_y_);
        gl::ActiveTexture(gl::TEXTURE0 + 1);
        gl::BindTexture(gl::TEXTURE_2D, tex_uv_);
        gl::ActiveTexture(gl::TEXTURE0 + 2);
        gl::BindTexture(gl::TEXTURE_2D, tex_u_);
        gl::ActiveTexture(gl::TEXTURE0 + 3);
        gl::BindTexture(gl::TEXTURE_2D, tex_v_);

        gl::BindVertexArray(vao_);
        gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
        gl::BufferData(gl::ARRAY_BUFFER, sizeof(verts), verts, gl::STREAM_DRAW);
        gl::DrawArrays(gl::TRIANGLE_STRIP, 0, 4);

        gl::ActiveTexture(gl::TEXTURE0);
        gl::BindVertexArray(0);
        canvas.RestoreState();
    }

    void DrawConnectingCard(ui::Context& ctx, const gfx::Rect& area) const {
        const ui::Theme& theme = *ctx.theme;
        gfx::Canvas& canvas = *ctx.canvas;
        canvas.FillRect(area, theme.page);

        const float card_w = std::clamp(area.w - 48.0f, 300.0f, 480.0f);
        const float card_h = 204.0f;
        const gfx::Rect card{area.CenterX() - card_w * 0.5f, area.CenterY() - card_h * 0.5f, card_w, card_h};
        canvas.FillRect(card, theme.dialog, theme.radius);
        canvas.StrokeRect(card, theme.panel_strong, 1.0f, theme.radius);

        canvas.PushClip(card.Inset(16.0f));
        const float max_text_w = card.w - 48.0f;

        const std::string title = app_title_.empty() ? "PC Stream" : app_title_;
        const float title_w = ctx.Text().Measure(title, theme.text_heading, gfx::FONT_BOLD);
        canvas.DrawText(title, card.CenterX() - std::min(title_w, max_text_w) * 0.5f,
                        card.y + 26.0f, theme.text_heading, theme.fg, gfx::FONT_BOLD);

        const std::string host_line = host_name_.empty() ? "Artemis PC Streaming" : host_name_;
        const float host_w = ctx.Text().Measure(host_line, theme.text_small, gfx::FONT_REGULAR);
        canvas.DrawText(host_line, card.CenterX() - std::min(host_w, max_text_w) * 0.5f,
                        card.y + 58.0f, theme.text_small, theme.text_dim, gfx::FONT_REGULAR);

        const gfx::Rect track{card.x + 28.0f, card.y + 96.0f, card.w - 56.0f, 6.0f};
        canvas.FillRect(track, theme.panel_strong, 3.0f);
        const double phase = std::fmod(std::max(0.0, pal::NowSeconds()) * 0.85, 1.0);
        const float bar_w = track.w * 0.34f;
        const float bar_x = track.x - bar_w + static_cast<float>(phase) * (track.w + bar_w);
        const gfx::Rect bar = track.Intersect(gfx::Rect{bar_x, track.y, bar_w, track.h});
        if (bar.w > 0.5f) {
            canvas.FillRect(bar, gfx::Color::Rgb(0x4C9AFF), 3.0f);
        }

        const auto stats = session_.Stats();
        const std::string status = stats.status_text.empty() ? "Connecting..." : stats.status_text;
        float status_sz = theme.text_body;
        float status_w = ctx.Text().Measure(status, status_sz, gfx::FONT_BOLD);
        if (status_w > max_text_w) {
            status_sz = theme.text_small;
            status_w = ctx.Text().Measure(status, status_sz, gfx::FONT_BOLD);
        }
        canvas.DrawText(status, card.CenterX() - std::min(status_w, max_text_w) * 0.5f,
                        card.y + 120.0f, status_sz, theme.fg, gfx::FONT_BOLD);

        const std::string hint = "Press Back or Esc to cancel";
        const float hint_w = ctx.Text().Measure(hint, theme.text_small, gfx::FONT_REGULAR);
        canvas.DrawText(hint, card.CenterX() - std::min(hint_w, max_text_w) * 0.5f,
                        card.y + 158.0f, theme.text_small, theme.text_dim, gfx::FONT_REGULAR);
        canvas.PopClip();
    }

    void DrawPerfHud(ui::Context& ctx, const gfx::Rect& area) const {
        const auto stats = session_.Stats();
        const float live_frame_ms =
            stats.frame_time_ms > 0.0
                ? static_cast<float>(stats.frame_time_ms)
                : (stats.presented_fps > 0.0 ? static_cast<float>(1000.0 / stats.presented_fps) : 0.0f);
        hud_history_.Sample(pal::NowSeconds(), live_frame_ms, static_cast<float>(stats.net_to_glass_ms));

        const Services::SafePadding safe = SafeMargins();
        const std::string codec_name = streaming::ToString(stats.codec);
        const std::string backend = stats.decoder_backend.empty() ? std::string("?") : stats.decoder_backend;
        const std::string up_suffix = active_upscaler_tag_.empty() ? std::string() : (" + " + active_upscaler_tag_);
        const float sz = ctx.theme->text_small;
        const float max_avail_w = std::max(0.0f, area.w - safe.left - safe.right - 24.0f);
        const std::string width_key =
            std::format("{}|{}|{}|{}x{}|{}|{:.1f}|{:.0f}", codec_name, backend, up_suffix,
                        stats.width, stats.height, stats.target_fps, sz, max_avail_w);
        if (width_key != hud_width_key_) {
            hud_width_key_ = width_key;
            const std::string tpl1 =
                std::format("{} ({}{}) {}x{} @ 240/240 fps  |  150.0 Mbps",
                            codec_name, backend, up_suffix, stats.width, stats.height);
            const std::string tpl2 =
                "RTT 99.9 ms  |  Dec 99.9 ms  |  N2G 99.9 ms  |  Loss 100.0%  |  Drop 9999  |  FEC 50% (9999)";
            hud_locked_width_ = ComputeLockedHudWidth(
                ctx.Text().Measure(tpl1, sz, gfx::FONT_BOLD),
                ctx.Text().Measure(tpl2, sz, gfx::FONT_REGULAR), max_avail_w, 24.0f);
        }

        const double shown_fps =
            stats.presented_fps > 0.0 ? stats.presented_fps : static_cast<double>(stats.target_fps);
        const std::string line1 = std::format(
            "{} ({}{}) {}x{} @ {:.0f}/{} fps  |  {:.1f} Mbps",
            codec_name, backend, up_suffix, stats.width, stats.height, shown_fps, stats.target_fps,
            stats.bitrate_kbps / 1000.0);
        const std::string line2 = std::format(
            "RTT {:.1f} ms  |  Dec {:.1f} ms  |  N2G {:.1f} ms  |  Loss {:.1f}%  |  Drop {}  |  FEC {}% ({})",
            stats.rtt_ms, stats.decode_ms, stats.net_to_glass_ms, stats.packet_loss_pct,
            stats.frames_dropped, stats.fec_percentage, stats.packets_recovered_fec);

        const float card_w = hud_locked_width_;
        const float plot_h = 52.0f;
        const float card_h = sz * 2.0f + plot_h + 44.0f;
        const gfx::Rect box{area.x + safe.left + 12.0f, area.y + safe.top + 12.0f, card_w, card_h};
        gfx::Canvas& canvas = *ctx.canvas;
        canvas.FillRect(box, gfx::Color{12, 16, 24, 195}, 8.0f);
        canvas.PushClip(box);
        canvas.DrawText(line1, box.x + 12.0f, box.y + 8.0f, sz, gfx::Color::Rgb(0x6FF7D0),
                        gfx::FONT_BOLD);
        canvas.DrawText(line2, box.x + 12.0f, box.y + 12.0f + sz, sz,
                        gfx::Color::Rgb(0xE0E6F0), gfx::FONT_REGULAR);

        const float ceiling_ms = hud_history_.CeilingMs();
        const float plot_y = box.y + card_h - plot_h - 10.0f;
        const gfx::Rect plot{box.x + 12.0f, plot_y, std::max(40.0f, card_w - 24.0f), plot_h};

        const float legend_sz = std::clamp(sz * 0.8f, 9.0f, 13.0f);
        const float legend_y = std::max(box.y + 15.0f + sz * 2.0f, plot_y - legend_sz - 4.0f);
        const gfx::Color frame_ok = gfx::Color::Rgb(0x6FF7D0);
        const gfx::Color frame_warn = gfx::Color::Rgb(0xFFD166);
        const gfx::Color frame_bad = gfx::Color::Rgb(0xFF6B6B);
        const gfx::Color n2g_col = gfx::Color::Rgb(0x4C9AFF).WithAlpha(0.85f);

        float lx = plot.x;
        canvas.FillRect({lx, legend_y + legend_sz * 0.45f, 10.0f, 2.0f}, frame_ok, 1.0f);
        lx += 14.0f;
        canvas.DrawText("Frame ms", lx, legend_y, legend_sz, frame_ok, gfx::FONT_REGULAR);
        lx += ctx.Text().Measure("Frame ms", legend_sz, gfx::FONT_REGULAR) + 14.0f;
        canvas.FillRect({lx, legend_y + legend_sz * 0.45f, 10.0f, 2.0f}, n2g_col, 1.0f);
        lx += 14.0f;
        canvas.DrawText("N2G ms", lx, legend_y, legend_sz, gfx::Color::Rgb(0x4C9AFF), gfx::FONT_REGULAR);

        const std::string ceil_text =
            std::fabs(ceiling_ms - 33.3f) < 0.2f ? std::string("33.3 ms")
                                                 : std::format("{:.0f} ms", ceiling_ms);
        const float ceil_w = ctx.Text().Measure(ceil_text, legend_sz, gfx::FONT_REGULAR);
        canvas.DrawText(ceil_text, plot.Right() - ceil_w, legend_y, legend_sz,
                        gfx::Color{224, 230, 240, 175}, gfx::FONT_REGULAR);

        canvas.FillRect(plot, gfx::Color{6, 10, 16, 195}, 4.0f);
        const gfx::Color border_col{255, 255, 255, 28};
        canvas.FillRect({plot.x, plot.y, plot.w, 1.0f}, border_col, 0.0f);
        canvas.FillRect({plot.x, plot.Bottom() - 1.0f, plot.w, 1.0f}, border_col, 0.0f);
        canvas.FillRect({plot.x, plot.y, 1.0f, plot.h}, border_col, 0.0f);
        canvas.FillRect({plot.Right() - 1.0f, plot.y, 1.0f, plot.h}, border_col, 0.0f);

        const float inner_top = plot.y + 3.0f;
        const float inner_bottom = plot.Bottom() - 3.0f;
        const float mid_y = HudGraphY(ceiling_ms * 0.5f, ceiling_ms, inner_top, inner_bottom);
        canvas.FillRect({plot.x + 1.0f, mid_y, std::max(0.0f, plot.w - 2.0f), 1.0f},
                        gfx::Color{255, 255, 255, 22}, 0.0f);

        const float budget_ms = 1000.0f / static_cast<float>(std::max(30, stats.target_fps));
        const float budget_y = HudGraphY(budget_ms, ceiling_ms, inner_top, inner_bottom);
        canvas.FillRect({plot.x + 1.0f, budget_y, std::max(0.0f, plot.w - 2.0f), 1.0f},
                        frame_ok.WithAlpha(0.32f), 0.0f);

        const std::size_t n = hud_history_.Count();
        if (n >= 2) {
            const float step = plot.w / static_cast<float>(StreamHudHistory::kSamples - 1);
            const float first_x = plot.Right() - step * static_cast<float>(n - 1);

            float prev_x = first_x;
            float prev_y = HudGraphY(hud_history_.N2gMsAt(0), ceiling_ms, inner_top, inner_bottom);
            for (std::size_t i = 1; i < n; ++i) {
                const float x = first_x + step * static_cast<float>(i);
                const float y = HudGraphY(hud_history_.N2gMsAt(i), ceiling_ms, inner_top, inner_bottom);
                ui::DrawLine(canvas, prev_x, prev_y, x, y, 1.5f, n2g_col);
                prev_x = x;
                prev_y = y;
            }

            prev_x = first_x;
            prev_y = HudGraphY(hud_history_.FrameMsAt(0), ceiling_ms, inner_top, inner_bottom);
            for (std::size_t i = 1; i < n; ++i) {
                const float x = first_x + step * static_cast<float>(i);
                const float fms = hud_history_.FrameMsAt(i);
                const float y = HudGraphY(fms, ceiling_ms, inner_top, inner_bottom);
                const gfx::Color seg_col = fms <= budget_ms * 1.35f ? frame_ok
                                         : fms <= budget_ms * 2.15f ? frame_warn
                                                                    : frame_bad;
                ui::DrawLine(canvas, prev_x, prev_y, x, y, 2.0f, seg_col);
                prev_x = x;
                prev_y = y;
            }
        }
        canvas.PopClip();
    }

    struct TouchFinger {
        float start_x = 0.0f;
        float start_y = 0.0f;
        float last_x = 0.0f;
        float last_y = 0.0f;
    };

    streaming::StreamSession session_;
    streaming::TouchInputRouter touch_router_;
    streaming::UpscalerMode upscaler_mode_ = streaming::UpscalerMode::Auto;
    int sharpness_pct_ = -1;
    bool last_is_upscaling_ = false;
    std::string active_upscaler_tag_;
    pal::media::DecodedVideoFrame current_frame_;
    std::uint64_t uploaded_seq_ = 0;
    bool frame_dirty_ = false;
    bool started_ = false;
    bool menu_open_ = false;
    MenuView menu_view_ = MenuView::Main;
    bool menu_built_emuden_host_ = false;
    bool settings_need_restart_ = false;
    bool show_perf_hud_ = false;
    mutable StreamHudHistory hud_history_;
    mutable std::string hud_width_key_;
    mutable float hud_locked_width_ = 0.0f;
    int applied_refresh_hz_ = 0;
    bool remote_kb_open_ = false;
    bool remote_kb_manual_ = false;
    std::string remote_kb_shadow_;
    bool has_direct_touch_interaction_ = false;
    float last_direct_touch_norm_y_ = 0.5f;
    std::uint16_t last_handled_focus_seq_ = 0;
    std::uint16_t dismissed_focus_seq_ = 0;
    bool focus_seq_initialized_ = false;
    streaming::TextInputFocusEvent host_text_state_{};
    float video_pan_y_ = 0.0f;
    bool had_stream_ = false;
    bool has_first_frame_ = false;
    bool stream_suspended_ = false;
    bool leaving_ = false;
    bool prev_chord_ = false;
    bool prev_guide_ = false;
    bool wait_release_ = false;
    bool has_last_gp_ = false;
    streaming::GamepadInputState last_gp_{};

    std::map<int, TouchFinger> active_fingers_;
    double touch_gesture_start_ = 0.0;
    int touch_max_fingers_ = 0;
    double touch_max_travel_ = 0.0;

    std::string focus_after_build_;
    std::string host_id_;
    int app_id_ = 0;
    streaming::HostProfile active_host_;
    streaming::StreamSettings active_settings_;
    streaming::StreamSettings edit_settings_;
    std::string host_name_;
    std::string app_title_;
    MenuLayout menu_{};
    gfx::Rect menu_area_{};
    gfx::Rect last_area_{};
    gfx::Rect last_video_rect_{};

    gl::UInt program_ = 0, rgba_program_ = 0, vao_ = 0, vbo_ = 0;
    gl::UInt fsr_easu_program_ = 0, fsr_rcas_program_ = 0;
    gl::UInt neural_feat1_program_ = 0, neural_subpix_program_ = 0, neural_synth_program_ = 0;
    gl::UInt tex_y_ = 0, tex_uv_ = 0, tex_u_ = 0, tex_v_ = 0, tex_rgba_ = 0;
    gl::UInt fbo_src_ = 0, tex_src_rgb_ = 0;
    gl::UInt fbo_feat1_ = 0, tex_feat1_ = 0;
    gl::UInt fbo_feat2_ = 0, tex_feat2_ = 0;
    gl::UInt fbo_up_ = 0, tex_up_ = 0;
    int fbo_src_w_ = 0, fbo_src_h_ = 0;
    int fbo_feat1_w_ = 0, fbo_feat1_h_ = 0;
    int fbo_feat2_w_ = 0, fbo_feat2_h_ = 0;
    int fbo_up_w_ = 0, fbo_up_h_ = 0;
    gl::Int u_view_ = -1, u_tex_y_ = -1, u_tex_uv_ = -1, u_tex_u_ = -1, u_tex_v_ = -1, u_is_nv12_ = -1;
    gl::Int u_rgba_view_ = -1, u_tex_rgba_ = -1;
    gl::Int u_easu_tex_ = -1, u_easu_src_size_ = -1, u_easu_inv_src_size_ = -1;
    gl::Int u_rcas_view_ = -1, u_rcas_tex_ = -1, u_rcas_inv_size_ = -1, u_rcas_sharpness_ = -1;
    gl::Int u_n1_tex_ = -1, u_n1_inv_src_size_ = -1;
    gl::Int u_n2_feat_ = -1, u_n2_inv_src_size_ = -1;
    gl::Int u_n3_tex_ = -1, u_n3_subpix_ = -1, u_n3_src_size_ = -1, u_n3_inv_src_size_ = -1;
    std::shared_ptr<pal::media::HwFrameOwner> active_hw_owner_;
    std::shared_ptr<pal::media::HwFrameOwner> prev_hw_owner_;
#if defined(__ANDROID__)
    AndroidEglVideoCalls egl_calls_;
    gl::UInt ext_program_ = 0, tex_ext_ = 0;
    gl::Int u_ext_view_ = -1, u_tex_ext_ = -1;
    EGLImageKHR active_egl_image_ = EGL_NO_IMAGE_KHR;
    EGLImageKHR prev_egl_image_ = EGL_NO_IMAGE_KHR;
#endif
    int tex_w_ = 0, tex_h_ = 0;
    pal::media::VideoPixelFormat tex_fmt_ = pal::media::VideoPixelFormat::Nv12;
};

bool HoldArtemisQuit() {
    if (ArtemisStreamScreen* screen = LiveStreamScreen()) {
        screen->StopForExit();
    }
    return false;
}

} // namespace

DEN_REGISTER_SCREEN("artemis_stream", ArtemisStreamScreen);
DEN_REGISTER_QUIT_HOLD(HoldArtemisQuit);

} // namespace den::app
