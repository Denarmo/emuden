// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Small lit 3D objects drawn among the canvas's 2D content: game boxes, cartridges, discs.
// They are drawn offscreen with a depth buffer at up to twice the resolution (smooth edges),
// then laid onto the canvas like an image, optionally fading and softly blurring (a glass
// shelf reflection).
//
// Coordinates are the canvas's units with y down; z comes towards the viewer. The camera
// looks at the canvas from the front (optionally pitched gently downwards), so an object at
// z = 0 is drawn at its canvas size.

#pragma once

#include <vector>

#include "den/base/result.h"
#include "den/gfx/types.h"

namespace den::gfx {

class Canvas;
class Device;

struct Mat4 {
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; // column-major

    static Mat4 Translate(float x, float y, float z);
    static Mat4 Scale(float x, float y, float z);
    static Mat4 RotateX(float radians);
    static Mat4 RotateY(float radians);
    static Mat4 RotateZ(float radians);
    Mat4 operator*(const Mat4& o) const;
};

/// What a surface is made of. The fragment shader picks PBR roughness, metallicity,
/// clearcoat, micro-grain, diffraction and texture by it.
enum class Part : int {
    Shell = 0,        // injection-moulded ABS plastic in the material's shell colour (bead-blasted grain)
    Label = 1,        // semi-gloss laminated cartridge/booklet label: cover through label_uv
    Spine = 2,        // printed spine under clear vinyl sleeve: spine_art, else a slice of cover
    DiscPrint = 3,    // a disc's printed side: disc_art, else framed cover with metallic hub band
    Dark = 4,         // shell colour, darker: recessed grooves, hinge creases, tray, IC chips
    Gloss = 5,        // cover under a clear vinyl keep-case sleeve: glossy clearcoat with soft wave
    Metal = 6,        // gleaming gold contacts (metallic PBR)
    Clear = 7,        // clear plastic lid/sleeve (two-pass transparent)
    DiscData = 8,     // silver CD data side: anisotropic radial rainbow diffraction
    Paper = 9,        // matte white card / label border
    Smoke = 10,       // tinted translucent plastic in shell colour (two-pass transparent, thickness Fresnel)
    Board = 11,       // green circuit board with copper traces and vias
    Steel = 12,       // brushed metal: battery, screws, IC pins, foil border, UMD hub
    Back = 13,        // a case's back under clear vinyl: back_art, else styled satin panel or shell
    Photo = 14,       // legacy photographed cartridge front: cart_art over shell colour
    Screen = 15,      // a console's screen: dark glass, or lit and showing the boot (Material::boot)
    Led = 16,         // a power light: dark, red once the console is on
    Print = 17,       // cover printed on satin cardboard: fine paper grain, satin sheen, or holographic foil
    Paint = 18,       // plastic in the vertex's own colour: u = red * 256 + green, v = blue (0..255)
    Sticker = 19,     // a small foil sticker: Material::sticker_art over holographic diffraction sheen
    CartonSpine = 20, // a cardboard box's spine: satin cardstock grain, or foil
    CartonBack = 21,  // a cardboard box's back: satin cardstock grain
    DiscHub = 22,     // a disc's clear polycarbonate inner clamping ring & stacking ridge (transparent)
    DiscDataDark = 23,// a PS1 black polycarbonate data side: jet-black with indigo/crimson diffraction
    DiscDataBlue = 24,// a PS2 CD cobalt-blue polycarbonate data side with cyan-violet diffraction
    DiscDataDvd = 25, // a DVD / GC / Wii champagne-silver data side with violet-gold diffraction
    AcrylicEdge = 26, // jewel-case / disc clear outer edge catching bright internal rim reflection (transparent)
    MetalGold = 27,   // metallic gold cartridge shell (Zelda gold carts) with subtle flake
    Frosted = 28,     // frosted translucent polycarbonate (PSP UMD caddy, frosted trays; transparent)
    BackPanel = 29,   // clean procedural satin back panel when back_art is absent
    Cardboard = 30,   // textured satin cardstock for box top/bottom/side flaps
};

struct MeshVertex {
    float x, y, z;    // y up in the mesh; Renderer3D::Model turns it to the canvas's y down
    float nx, ny, nz;
    float u, v;       // 0..1, mapped into the part's uv rectangle
    float part;
    float ao = 1.0f;  // baked cavity / ambient occlusion factor (0..1)
};

class Mesh3D {
public:
    Mesh3D() = default;
    ~Mesh3D();
    Mesh3D(const Mesh3D&) = delete;
    Mesh3D& operator=(const Mesh3D&) = delete;
    /// Uploads the vertices (triangles, counter-clockwise from outside).
    void Set(const std::vector<MeshVertex>& vertices);
    bool Empty() const {
        return count_ == 0;
    }

private:
    friend class Renderer3D;
    unsigned int vao_ = 0, vbo_ = 0;
    int count_ = 0;
};

struct Material {
    Color shell{90, 90, 100, 255}; // its alpha is how opaque Smoke is
    Texture cover;                 // the label, spine, sleeve and disc print; none: plain card
    Rect label_uv{0, 0, 1, 1};     // the part of the cover on the label or sleeve
    Rect spine_uv{0, 0, 0.08f, 1};
    // Pictures of the other faces, each optional: what Back, Spine, Photo and DiscPrint show.
    Texture back_art, spine_art, cart_art, disc_art;
    Texture sticker_art;      // what Sticker shows (a ROM hack's "HACK")
    Rect cart_uv{0, 0, 1, 1}; // the part of cart_art the cartridge fills
    Rect sticker{0, 0, 0, 0};
    // A console switching on: below 0 off; 0..1 the screen lighting up, the cover (label_uv)
    // sliding down onto it from 1 to 2 and resting there after.
    float boot = -1;
    bool foil = false;           // Print as holographic foil instead of satin card
    float light = 1.0f;          // multiplies the result: side objects are darker
    Color env_tint{120, 150, 210, 255}; // console/backdrop accent for subtle studio fill & rim reflection
    float env_strength = 0.28f;  // 0: neutral studio; ~0.25..0.35: subtle console-tinted reflection
    bool metallic_shell = false; // renders Shell as metallic gold/anodized plastic
    bool glossy_shell = false;   // glossy polycarbonate finish (GBC / jewel GBA / translucent photos)
    // Optional sticker region in front photo UV (0..1) for dual-material plastic vs laminated label PBR.
    Rect photo_label{0, 0, 0, 0};
    // Soft analytical cast shadow on a box's front UV (0..1): (x, y, w, h), w <= 0 disables.
    Rect cast_shadow{0, 0, 0, 0};
    float cast_shadow_strength = 0.0f;
};

struct ProjectedPoint {
    float x = 0, y = 0; // canvas coordinates
    float scale = 1.0f; // perspective scale factor at this depth
};

class Renderer3D {
public:
    Status Init(Device& device);
    /// Flushes the canvas and starts drawing the part `clip` (canvas units) of the 3D view.
    /// `camera_pitch` gently pitches the camera downward (radians) pivoting around `pivot_y`
    /// (canvas y; negative uses canvas vertical centre).
    void Begin(Canvas& canvas, const Rect& clip, float camera_pitch = 0.0f, float pivot_y = -1.0f);
    /// Opaque parts first; then DrawClear for the clear plastic of the same objects (drawn
    /// back-faces first, then front-faces, so translucent shells never self-overlap).
    /// `mirrored` draws a reflection (the model flipped in y by the caller).
    void Draw(const Mesh3D& mesh, const Mat4& model, const Material& material, bool mirrored = false);
    void DrawClear(const Mesh3D& mesh, const Mat4& model, const Material& material, bool mirrored = false);
    /// Lays what was drawn onto the canvas over `clip`, its opacity going smoothly from `top`
    /// to `bottom`. When `blur_px > 0`, applies a progressive distance-dependent reflection blur.
    void End(Canvas& canvas, float top = 1.0f, float bottom = 1.0f, float blur_px = 0.0f);
    /// Releases the offscreen colour/depth render targets; recreated lazily on next Begin().
    void TrimTargets();

    /// Projects a point in canvas 3D space using the same camera as `Begin`.
    static ProjectedPoint Project(float canvas_w, float canvas_h, float x, float y, float z,
                                  float camera_pitch = 0.0f, float pivot_y = -1.0f);

    /// Puts a mesh at canvas point (x, y, z), turned by yaw (about the vertical), pitch and roll,
    /// with y flipped from the mesh's y-up.
    static Mat4 Model(float x, float y, float z, float yaw, float pitch = 0, float roll = 0);

private:
    void Target(int width, int height);
    void Submit(const Mesh3D& mesh, const Mat4& model, const Material& material, bool mirrored);

    unsigned int program_ = 0, composite_program_ = 0;
    unsigned int fbo_ = 0, color_ = 0, depth_ = 0;
    unsigned int quad_vao_ = 0, quad_vbo_ = 0;
    int fbo_w_ = 0, fbo_h_ = 0, draw_w_ = 0, draw_h_ = 0;
    float canvas_w_ = 1280.0f, canvas_h_ = 720.0f;
    float pivot_y_ = 360.0f;
    float cam_x_ = 0.0f, cam_y_ = 0.0f, cam_z_ = 1000.0f;
    int u_view_proj_ = -1, u_model_ = -1, u_world_ = -1, u_rot_ = -1, u_cam_pos_ = -1;
    int u_shell_ = -1, u_label_ = -1, u_spine_ = -1, u_light_ = -1, u_has_tex_ = -1, u_tex_ = -1;
    int u_clear_ = -1, u_arts_ = -1, u_cart_uv_ = -1, u_sticker_ = -1, u_boot_ = -1, u_foil_ = -1;
    int u_env_ = -1, u_metallic_ = -1, u_photo_label_ = -1, u_cast_shadow_ = -1, u_cast_strength_ = -1;
    int u_art_[5] = {-1, -1, -1, -1, -1};
    int cu_tex_ = -1, cu_rect_ = -1, cu_uv_max_ = -1, cu_fade_ = -1, cu_texel_ = -1;
    Rect clip_;
    Mat4 view_proj_;
};

} // namespace den::gfx
