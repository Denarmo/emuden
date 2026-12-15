// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "den/gfx/mesh3d.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

#include "den/gfx/canvas.h"
#include "den/gfx/device.h"
#include "den/gfx/gl.h"
#include "mesh3d_shader.h"

namespace den::gfx {

namespace {

constexpr gl::Enum CW = 0x0900, CCW = 0x0901, LEQUAL = 0x0203;
constexpr float FIELD_OF_VIEW = 0.52f; // radians, about 30 degrees: a mild perspective
constexpr float SUPERSAMPLE = 2.0f;    // offscreen pixels per screen pixel, each way
constexpr int MAX_TARGET = 4096;

Mat4 CameraView(float w, float h, float camera_pitch, float pivot_y, float& distance, float& cam_y, float& cam_z) {
    distance = h * 0.5f / std::tan(FIELD_OF_VIEW * 0.5f);
    const float py = pivot_y >= 0.0f ? pivot_y : h * 0.5f;
    const float dy = py - h * 0.5f;
    const float cp = std::cos(camera_pitch), sp = std::sin(camera_pitch);
    cam_y = dy * cp + distance * sp;
    cam_z = -dy * sp + distance * cp;
    return Mat4::Translate(0, -dy, -distance) * Mat4::RotateX(camera_pitch) * Mat4::Scale(1, -1, 1) *
           Mat4::Translate(-w * 0.5f, -py, 0);
}

Mat4 Projection(float w, float h, float distance) {
    const float near_z = distance * 0.2f, far_z = distance * 3.0f;
    const float f = 1.0f / std::tan(FIELD_OF_VIEW * 0.5f);
    Mat4 proj;
    proj.m[0] = f * h / w;
    proj.m[5] = f;
    proj.m[10] = (far_z + near_z) / (near_z - far_z);
    proj.m[11] = -1;
    proj.m[14] = 2 * far_z * near_z / (near_z - far_z);
    proj.m[15] = 0;
    return proj;
}

} // namespace

Mat4 Mat4::Translate(float x, float y, float z) {
    Mat4 r;
    r.m[12] = x;
    r.m[13] = y;
    r.m[14] = z;
    return r;
}

Mat4 Mat4::Scale(float x, float y, float z) {
    Mat4 r;
    r.m[0] = x;
    r.m[5] = y;
    r.m[10] = z;
    return r;
}

Mat4 Mat4::RotateX(float a) {
    Mat4 r;
    r.m[5] = std::cos(a);
    r.m[6] = std::sin(a);
    r.m[9] = -std::sin(a);
    r.m[10] = std::cos(a);
    return r;
}

Mat4 Mat4::RotateY(float a) {
    Mat4 r;
    r.m[0] = std::cos(a);
    r.m[2] = -std::sin(a);
    r.m[8] = std::sin(a);
    r.m[10] = std::cos(a);
    return r;
}

Mat4 Mat4::RotateZ(float a) {
    Mat4 r;
    r.m[0] = std::cos(a);
    r.m[1] = std::sin(a);
    r.m[4] = -std::sin(a);
    r.m[5] = std::cos(a);
    return r;
}

Mat4 Mat4::operator*(const Mat4& o) const {
    Mat4 r;
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0;
            for (int k = 0; k < 4; ++k) {
                sum += m[k * 4 + row] * o.m[col * 4 + k];
            }
            r.m[col * 4 + row] = sum;
        }
    }
    return r;
}

Mesh3D::~Mesh3D() {
    if (vbo_ != 0) {
        gl::DeleteBuffers(1, &vbo_);
        gl::DeleteVertexArrays(1, &vao_);
    }
}

void Mesh3D::Set(const std::vector<MeshVertex>& vertices) {
    // Made mid-frame, it must leave the canvas's buffers bound, or the canvas writes into it.
    gl::Int vao = 0, buffer = 0;
    gl::GetIntegerv(gl::VERTEX_ARRAY_BINDING, &vao);
    gl::GetIntegerv(gl::ARRAY_BUFFER_BINDING, &buffer);
    if (vao_ == 0) {
        gl::GenVertexArrays(1, &vao_);
        gl::GenBuffers(1, &vbo_);
        gl::BindVertexArray(vao_);
        gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
        const int sizes[] = {3, 3, 2, 1, 1};
        std::size_t offset = 0;
        for (unsigned int i = 0; i < 5; ++i) {
            gl::EnableVertexAttribArray(i);
            gl::VertexAttribPointer(i, sizes[i], gl::FLOAT, gl::FALSE_, sizeof(MeshVertex),
                                    reinterpret_cast<const void*>(offset));
            offset += sizes[i] * sizeof(float);
        }
    } else {
        gl::BindVertexArray(vao_);
        gl::BindBuffer(gl::ARRAY_BUFFER, vbo_);
    }
    gl::BufferData(gl::ARRAY_BUFFER, static_cast<gl::Sizeiptr>(vertices.size() * sizeof(MeshVertex)),
                   vertices.data(), gl::STATIC_DRAW);
    gl::BindVertexArray(static_cast<unsigned int>(vao));
    gl::BindBuffer(gl::ARRAY_BUFFER, static_cast<unsigned int>(buffer));
    count_ = static_cast<int>(vertices.size());
}

Status Renderer3D::Init(Device& device) {
    const std::string frag = std::string(mesh_shaders::FRAGMENT_HEAD) + mesh_shaders::FRAGMENT_TAIL;
    program_ = device.CreateProgram(mesh_shaders::VERTEX, frag,
                                    {"a_pos", "a_normal", "a_uv", "a_part", "a_ao"});
    if (!program_) {
        return Status::Fail("the 3D shader did not compile");
    }
    composite_program_ = device.CreateProgram(mesh_shaders::COMPOSITE_VERTEX, mesh_shaders::COMPOSITE_FRAGMENT,
                                              {"a_uv"});
    if (!composite_program_) {
        return Status::Fail("the 3D composite shader did not compile");
    }
    const auto at = [&](const char* name) { return gl::GetUniformLocation(program_, name); };
    u_view_proj_ = at("u_view_proj");
    u_model_ = at("u_model");
    u_world_ = at("u_world");
    u_rot_ = at("u_rot");
    u_cam_pos_ = at("u_cam_pos");
    u_shell_ = at("u_shell");
    u_label_ = at("u_label");
    u_spine_ = at("u_spine");
    u_light_ = at("u_light");
    u_has_tex_ = at("u_has_tex");
    u_tex_ = at("u_tex");
    u_clear_ = at("u_clear");
    u_arts_ = at("u_arts");
    u_cart_uv_ = at("u_cart_uv");
    u_sticker_ = at("u_sticker");
    u_boot_ = at("u_boot");
    u_foil_ = at("u_foil");
    u_env_ = at("u_env");
    u_metallic_ = at("u_metallic");
    u_photo_label_ = at("u_photo_label");
    u_cast_shadow_ = at("u_cast_shadow");
    u_cast_strength_ = at("u_cast_strength");
    const char* arts[] = {"u_back_art", "u_spine_art", "u_cart_art", "u_disc_art", "u_sticker_art"};
    for (int i = 0; i < 5; ++i) {
        u_art_[i] = at(arts[i]);
    }
    const auto cat = [&](const char* name) { return gl::GetUniformLocation(composite_program_, name); };
    cu_tex_ = cat("u_tex");
    cu_rect_ = cat("u_rect");
    cu_uv_max_ = cat("u_uv_max");
    cu_fade_ = cat("u_fade");
    cu_texel_ = cat("u_texel");

    gl::GenFramebuffers(1, &fbo_);
    gl::GenTextures(1, &color_);
    gl::GenRenderbuffers(1, &depth_);

    static constexpr float QUAD[] = {0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1};
    gl::Int prev_vao = 0, prev_vbo = 0;
    gl::GetIntegerv(gl::VERTEX_ARRAY_BINDING, &prev_vao);
    gl::GetIntegerv(gl::ARRAY_BUFFER_BINDING, &prev_vbo);
    gl::GenVertexArrays(1, &quad_vao_);
    gl::GenBuffers(1, &quad_vbo_);
    gl::BindVertexArray(quad_vao_);
    gl::BindBuffer(gl::ARRAY_BUFFER, quad_vbo_);
    gl::BufferData(gl::ARRAY_BUFFER, sizeof(QUAD), QUAD, gl::STATIC_DRAW);
    gl::EnableVertexAttribArray(0);
    gl::VertexAttribPointer(0, 2, gl::FLOAT, gl::FALSE_, 2 * sizeof(float), nullptr);
    gl::BindVertexArray(static_cast<unsigned int>(prev_vao));
    gl::BindBuffer(gl::ARRAY_BUFFER, static_cast<unsigned int>(prev_vbo));
    return {};
}

// Grows the offscreen target to at least this size; it never shrinks, Begin draws in a corner.
void Renderer3D::Target(int width, int height) {
    if (fbo_ == 0) {
        gl::GenFramebuffers(1, &fbo_);
        gl::GenTextures(1, &color_);
        gl::GenRenderbuffers(1, &depth_);
    }
    if (width <= fbo_w_ && height <= fbo_h_) {
        return;
    }
    fbo_w_ = std::max(width, fbo_w_);
    fbo_h_ = std::max(height, fbo_h_);
    gl::BindTexture(gl::TEXTURE_2D, color_);
    gl::TexImage2D(gl::TEXTURE_2D, 0, static_cast<int>(gl::RGBA8), fbo_w_, fbo_h_, 0, gl::RGBA, gl::UNSIGNED_BYTE,
                   nullptr);
    gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, static_cast<int>(gl::LINEAR));
    gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, static_cast<int>(gl::LINEAR));
    gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, static_cast<int>(gl::CLAMP_TO_EDGE));
    gl::TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, static_cast<int>(gl::CLAMP_TO_EDGE));
    gl::BindRenderbuffer(gl::RENDERBUFFER, depth_);
    gl::RenderbufferStorage(gl::RENDERBUFFER, gl::DEPTH_COMPONENT24, fbo_w_, fbo_h_);
    gl::BindFramebuffer(gl::FRAMEBUFFER, fbo_);
    gl::FramebufferTexture2D(gl::FRAMEBUFFER, gl::COLOR_ATTACHMENT0, gl::TEXTURE_2D, color_, 0);
    gl::FramebufferRenderbuffer(gl::FRAMEBUFFER, gl::DEPTH_ATTACHMENT, gl::RENDERBUFFER, depth_);
}

Mat4 Renderer3D::Model(float x, float y, float z, float yaw, float pitch, float roll) {
    return Mat4::Translate(x, y, z) * Mat4::Scale(1, -1, 1) * Mat4::RotateY(yaw) * Mat4::RotateX(pitch) *
           Mat4::RotateZ(roll);
}

ProjectedPoint Renderer3D::Project(float canvas_w, float canvas_h, float x, float y, float z,
                                   float camera_pitch, float pivot_y) {
    float distance = 1.0f, cy = 0.0f, cz = 1.0f;
    const Mat4 view = CameraView(canvas_w, canvas_h, camera_pitch, pivot_y, distance, cy, cz);
    const Mat4 vp = Projection(canvas_w, canvas_h, distance) * view;
    const float cx = vp.m[0] * x + vp.m[4] * y + vp.m[8] * z + vp.m[12];
    const float cy_ndc = vp.m[1] * x + vp.m[5] * y + vp.m[9] * z + vp.m[13];
    const float cw = vp.m[3] * x + vp.m[7] * y + vp.m[11] * z + vp.m[15];
    const float inv_w = cw > 1e-3f ? 1.0f / cw : 1.0f;
    return ProjectedPoint{(cx * inv_w * 0.5f + 0.5f) * canvas_w,
                          (0.5f - cy_ndc * inv_w * 0.5f) * canvas_h,
                          distance * inv_w};
}

void Renderer3D::Begin(Canvas& canvas, const Rect& clip, float camera_pitch, float pivot_y) {
    canvas.Flush();
    canvas_w_ = canvas.Width();
    canvas_h_ = canvas.Height();
    clip_ = clip.Intersect(Rect{0, 0, canvas_w_, canvas_h_});
    const float pixels = canvas.Scale() * SUPERSAMPLE;
    draw_w_ = std::clamp(static_cast<int>(clip_.w * pixels), 1, MAX_TARGET);
    draw_h_ = std::clamp(static_cast<int>(clip_.h * pixels), 1, MAX_TARGET);
    Target(draw_w_, draw_h_);

    pivot_y_ = pivot_y >= 0.0f ? pivot_y : canvas_h_ * 0.5f;
    float distance = 1.0f;
    cam_x_ = 0.0f;
    const Mat4 view = CameraView(canvas_w_, canvas_h_, camera_pitch, pivot_y_, distance, cam_y_, cam_z_);
    const Mat4 proj = Projection(canvas_w_, canvas_h_, distance);
    // Only `clip` of the whole view goes into the target: stretch that part to fill it.
    const float x0 = clip_.x / canvas_w_ * 2 - 1, x1 = clip_.Right() / canvas_w_ * 2 - 1;
    const float y0 = 1 - clip_.Bottom() / canvas_h_ * 2, y1 = 1 - clip_.y / canvas_h_ * 2;
    Mat4 crop = Mat4::Scale(2 / std::max(1e-4f, x1 - x0), 2 / std::max(1e-4f, y1 - y0), 1);
    crop.m[12] = -(x0 + x1) / std::max(1e-4f, x1 - x0);
    crop.m[13] = -(y0 + y1) / std::max(1e-4f, y1 - y0);
    view_proj_ = crop * proj * view;

    gl::BindFramebuffer(gl::FRAMEBUFFER, fbo_);
    gl::Viewport(0, 0, draw_w_, draw_h_);
    gl::Disable(gl::SCISSOR_TEST);
    gl::ColorMask(gl::TRUE_, gl::TRUE_, gl::TRUE_, gl::TRUE_);
    gl::DepthMask(gl::TRUE_);
    gl::ClearColor(0, 0, 0, 0);
    gl::Clear(gl::COLOR_BUFFER_BIT | gl::DEPTH_BUFFER_BIT);
    gl::Enable(gl::DEPTH_TEST);
    gl::DepthFunc(LEQUAL);
    gl::Enable(gl::CULL_FACE);
    gl::CullFace(gl::BACK);
    gl::Disable(gl::BLEND);
    gl::UseProgram(program_);
    gl::UniformMatrix4fv(u_view_proj_, 1, gl::FALSE_, view_proj_.m);
    gl::Uniform3f(u_cam_pos_, cam_x_, cam_y_, cam_z_);
    gl::Uniform1i(u_tex_, 0);
    for (int i = 0; i < 5; ++i) {
        gl::Uniform1i(u_art_[i], i + 1);
    }
    gl::ActiveTexture(gl::TEXTURE0);
}

void Renderer3D::Submit(const Mesh3D& mesh, const Mat4& model, const Material& material, bool mirrored) {
    if (mesh.Empty()) {
        return;
    }
    gl::FrontFace(mirrored ? CW : CCW);
    // World coordinates in y-up space centred at the pivot (matches cam_x_, cam_y_, cam_z_).
    const Mat4 world = Mat4::Scale(1, -1, 1) * Mat4::Translate(-canvas_w_ * 0.5f, -pivot_y_, 0) * model;
    // Normals stay y-up; a mirrored reflection keeps the real object's lighting orientation.
    Mat4 rot = mirrored ? model : (Mat4::Scale(1, -1, 1) * model);
    rot.m[12] = rot.m[13] = rot.m[14] = 0;
    gl::UniformMatrix4fv(u_model_, 1, gl::FALSE_, model.m);
    gl::UniformMatrix4fv(u_world_, 1, gl::FALSE_, world.m);
    gl::UniformMatrix4fv(u_rot_, 1, gl::FALSE_, rot.m);
    const Color c = material.shell;
    gl::Uniform4f(u_shell_, c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f);
    const Rect& l = material.label_uv;
    const Rect& s = material.spine_uv;
    gl::Uniform4f(u_label_, l.x, l.y, l.w, l.h);
    gl::Uniform4f(u_spine_, s.x, s.y, s.w, s.h);
    gl::Uniform1f(u_light_, material.light);
    gl::Uniform1i(u_has_tex_, material.cover ? 1 : 0);
    const Texture* arts[] = {&material.back_art, &material.spine_art, &material.cart_art, &material.disc_art,
                             &material.sticker_art};
    int present = 0;
    for (int i = 0; i < 5; ++i) {
        if (*arts[i]) {
            present |= 1 << i;
            gl::ActiveTexture(gl::TEXTURE0 + 1 + i);
            gl::BindTexture(gl::TEXTURE_2D, arts[i]->id);
        }
    }
    gl::ActiveTexture(gl::TEXTURE0);
    gl::Uniform1i(u_arts_, present);
    const Rect& cu = material.cart_uv;
    gl::Uniform4f(u_cart_uv_, cu.x, cu.y, cu.w, cu.h);
    const Rect& st = material.sticker;
    gl::Uniform4f(u_sticker_, st.x, st.y, st.w, st.h);
    gl::Uniform1f(u_boot_, material.boot);
    gl::Uniform1i(u_foil_, material.foil ? 1 : 0);
    const Color env = material.env_tint;
    gl::Uniform4f(u_env_, env.r / 255.0f, env.g / 255.0f, env.b / 255.0f, material.env_strength);
    const int finish = material.metallic_shell ? 1 : (material.glossy_shell ? 2 : 0);
    gl::Uniform1i(u_metallic_, finish);
    const Rect& pl = material.photo_label;
    gl::Uniform4f(u_photo_label_, pl.x, pl.y, pl.w, pl.h);
    const Rect& cs = material.cast_shadow;
    gl::Uniform4f(u_cast_shadow_, cs.x, cs.y, cs.w, cs.h);
    gl::Uniform1f(u_cast_strength_, material.cast_shadow_strength);
    gl::BindTexture(gl::TEXTURE_2D, material.cover.id);
    gl::BindVertexArray(mesh.vao_);
    gl::DrawArrays(gl::TRIANGLES, 0, mesh.count_);
    gl::BindVertexArray(0);
}

void Renderer3D::Draw(const Mesh3D& mesh, const Mat4& model, const Material& material, bool mirrored) {
    gl::Uniform1i(u_clear_, 0);
    Submit(mesh, model, material, mirrored);
}

void Renderer3D::DrawClear(const Mesh3D& mesh, const Mat4& model, const Material& material, bool mirrored) {
    if (mesh.Empty()) {
        return;
    }
    // Two-pass back-then-front transparency so translucent shells and clear lids never self-overlap.
    gl::Enable(gl::CULL_FACE);
    gl::DepthMask(gl::FALSE_);
    gl::Enable(gl::BLEND);
    gl::BlendFuncSeparate(gl::SRC_ALPHA, gl::ONE_MINUS_SRC_ALPHA, gl::ONE, gl::ONE_MINUS_SRC_ALPHA);
    gl::Uniform1i(u_clear_, 1);
    gl::CullFace(gl::FRONT);
    Submit(mesh, model, material, mirrored);
    gl::CullFace(gl::BACK);
    Submit(mesh, model, material, mirrored);
    gl::Disable(gl::BLEND);
    gl::DepthMask(gl::TRUE_);
}

void Renderer3D::End(Canvas& canvas, float top, float bottom, float blur_px) {
    gl::FrontFace(CCW);
    gl::CullFace(gl::BACK);
    gl::Disable(gl::CULL_FACE);
    gl::Disable(gl::DEPTH_TEST);
    canvas.RestoreState();
    if (clip_.w <= 0.0f || clip_.h <= 0.0f) {
        return;
    }
    const float uw = static_cast<float>(draw_w_) / static_cast<float>(fbo_w_);
    const float uh = static_cast<float>(draw_h_) / static_cast<float>(fbo_h_);
    const float x0 = clip_.x / canvas_w_ * 2.0f - 1.0f;
    const float x1 = clip_.Right() / canvas_w_ * 2.0f - 1.0f;
    const float y_top = 1.0f - clip_.y / canvas_h_ * 2.0f;
    const float y_bot = 1.0f - clip_.Bottom() / canvas_h_ * 2.0f;

    gl::UseProgram(composite_program_);
    gl::ActiveTexture(gl::TEXTURE0);
    gl::BindTexture(gl::TEXTURE_2D, color_);
    gl::Uniform1i(cu_tex_, 0);
    gl::Uniform4f(cu_rect_, x0, y_top, x1, y_bot);
    gl::Uniform2f(cu_uv_max_, uw, uh);
    gl::Uniform3f(cu_fade_, top, bottom, blur_px * canvas.Scale() * SUPERSAMPLE);
    gl::Uniform2f(cu_texel_, 1.0f / static_cast<float>(fbo_w_), 1.0f / static_cast<float>(fbo_h_));
    gl::BindVertexArray(quad_vao_);
    gl::DrawArrays(gl::TRIANGLES, 0, 6);
    gl::BindVertexArray(0);
    canvas.RestoreState();
}

void Renderer3D::TrimTargets() {
    if (fbo_ != 0) {
        gl::DeleteFramebuffers(1, &fbo_);
        fbo_ = 0;
    }
    if (color_ != 0) {
        gl::DeleteTextures(1, &color_);
        color_ = 0;
    }
    if (depth_ != 0) {
        gl::DeleteRenderbuffers(1, &depth_);
        depth_ = 0;
    }
    fbo_w_ = 0;
    fbo_h_ = 0;
    draw_w_ = 0;
    draw_h_ = 0;
}

} // namespace den::gfx
