// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Interactive 3D Game Manual Browser & Page-Turning Reader (route "manual", param "id"):
// - Searches Internet Archive retro manual archives or imports a local PDF
// - Renders the physical manual in 3D PBR studio lighting (closed cover, spine staples,
//   arched open two-page spreads, dynamic page-stack thickness, and animated curved 3D page turns)
// - Lets you spin 360 deg around the manual, tilt, zoom, and flip/drag pages by touch, mouse, or pad

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "den/app/app.h"
#include "den/app/frame.h"
#include "den/app/pages.h"
#include "den/app/registry.h"
#include "den/app/shelf_parts.h"
#include "den/base/files.h"
#include "den/base/jobs.h"
#include "den/gfx/canvas.h"
#include "den/gfx/images.h"
#include "den/gfx/mesh3d.h"
#include "den/gfx/mesh_shapes.h"
#include "den/library/manuals.h"
#include "den/platform/pal.h"
#include "den/platform/pdf.h"
#include "den/ui/page.h"

namespace den::app {

namespace {

constexpr float PI = 3.14159265f;
constexpr float MAX_PITCH = 1.15f; // ~66 deg up/down inspection tilt
constexpr float MIN_ZOOM = 0.85f;
constexpr float MAX_ZOOM = 2.80f;

std::string FormatBytes(std::uint64_t bytes) {
    if (bytes == 0) return {};
    if (bytes >= (1ULL << 20)) {
        return std::format("{:.1f} MB", static_cast<double>(bytes) / static_cast<double>(1ULL << 20));
    }
    return std::format("{} KB", std::max<std::uint64_t>(1, bytes / 1024));
}

void PushQuad(std::vector<gfx::MeshVertex>& out,
              const gfx::MeshVertex& a, const gfx::MeshVertex& b,
              const gfx::MeshVertex& c, const gfx::MeshVertex& d) {
    out.push_back(a);
    out.push_back(b);
    out.push_back(c);
    out.push_back(a);
    out.push_back(c);
    out.push_back(d);
}

// Builds a closed physical saddle-stitched manual booklet centred on origin (height = 1.0).
void BuildClosedManualMesh(std::vector<gfx::MeshVertex>& out, float aspect, float depth) {
    out.clear();
    const float a = std::clamp(aspect, 0.45f, 1.45f);
    const float d = std::clamp(depth, 0.022f, 0.085f);
    gfx::SlabParts parts;
    parts.front = gfx::Part::Print;
    parts.back = gfx::Part::CartonBack;
    parts.spine = gfx::Part::CartonSpine;
    parts.side = gfx::Part::Paper;
    parts.top_bottom = gfx::Part::Paper;
    parts.bevel = gfx::Part::Paper;
    parts.ao_front = 1.0f;
    parts.ao_back = 1.0f;
    parts.ao_wall = 0.88f;
    gfx::AddSlab(out, gfx::RoundedOutline(a, 1.0f, 0.008f, 0.008f, 0.0f, 4), d, 0.004f, parts, 0, 0, 0, 3);

    // Subtle hinge crease along front cover spine.
    gfx::AddBox(out, 0.004f, 0.985f, 0.002f, gfx::Part::Dark, -a * 0.5f + 0.022f, 0.0f, d * 0.5f + 0.0005f, 0.58f);
    // Two brushed-steel saddle-stitch staples on the spine (-x).
    for (const float sy : {-0.24f, 0.24f}) {
        gfx::AddBox(out, 0.0045f, 0.070f, 0.006f, gfx::Part::Steel, -a * 0.5f - 0.0015f, sy, 0.0f, 0.94f);
    }
}

// Builds one open half-spread (left when `left_half == true`, right otherwise) with realistic
// parabolic page arch out of the center spine gutter (x = 0), dynamic stack thickness, paper
// fore/top/bottom edges, and back cover sheet underneath.
void BuildOpenHalfMesh(std::vector<gfx::MeshVertex>& out, float page_w, bool left_half,
                       float stack_thick) {
    out.clear();
    const float w = std::clamp(page_w, 0.45f, 1.35f);
    const float t = std::clamp(stack_thick, 0.008f, 0.055f);
    const float arch = 0.028f;
    const int segs = 12;
    const float half_h = 0.5f;

    auto pos_front = [&](float s) -> std::pair<float, float> {
        // s in [0..1]: 0 at spine (x=0), 1 at outer fore-edge (x = +/- w)
        const float x = left_half ? -s * w : s * w;
        const float z = t * 0.5f + arch * std::sin(PI * std::pow(s, 0.85f));
        return {x, z};
    };
    auto normal_front = [&](float s) -> std::pair<float, float> {
        const float eps = 0.02f;
        const auto [x0, z0] = pos_front(std::max(0.0f, s - eps));
        const auto [x1, z1] = pos_front(std::min(1.0f, s + eps));
        const float dx = x1 - x0;
        const float dz = z1 - z0;
        // Tangent along increasing x:
        const float tx = left_half ? -dx : dx;
        const float tz = left_half ? -dz : dz;
        float nx = -tz;
        float nz = tx;
        const float len = std::max(1e-4f, std::hypot(nx, nz));
        return {nx / len, nz / len};
    };

    const float back_z = -t * 0.5f;

    // 1. Curved printed front page surface (Part::Print) with baked spine gutter AO.
    for (int i = 0; i < segs; ++i) {
        const float s0 = static_cast<float>(i) / static_cast<float>(segs);
        const float s1 = static_cast<float>(i + 1) / static_cast<float>(segs);
        const auto [x0, z0] = pos_front(s0);
        const auto [x1, z1] = pos_front(s1);
        const auto [nx0, nz0] = normal_front(s0);
        const auto [nx1, nz1] = normal_front(s1);

        // Gutter AO darkens gently right inside the center crease (s < 0.14).
        const float ao0 = 0.58f + 0.42f * std::clamp(s0 / 0.16f, 0.0f, 1.0f);
        const float ao1 = 0.58f + 0.42f * std::clamp(s1 / 0.16f, 0.0f, 1.0f);

        // Left half U runs 0 (outer edge, s=1) -> 1 (spine, s=0);
        // Right half U runs 0 (spine, s=0) -> 1 (outer edge, s=1).
        // V runs 0 at top (+half_h) -> 1 at bottom (-half_h) matching image coordinates.
        const float u0 = left_half ? (1.0f - s0) : s0;
        const float u1 = left_half ? (1.0f - s1) : s1;

        if (!left_half) {
            // x0 < x1: CCW front face (+z)
            PushQuad(out,
                     {x0, -half_h, z0, nx0, 0, nz0, u0, 1.0f, static_cast<float>(gfx::Part::Print), ao0},
                     {x1, -half_h, z1, nx1, 0, nz1, u1, 1.0f, static_cast<float>(gfx::Part::Print), ao1},
                     {x1, half_h, z1, nx1, 0, nz1, u1, 0.0f, static_cast<float>(gfx::Part::Print), ao1},
                     {x0, half_h, z0, nx0, 0, nz0, u0, 0.0f, static_cast<float>(gfx::Part::Print), ao0});
        } else {
            // x1 < x0: keep CCW front face (+z)
            PushQuad(out,
                     {x1, -half_h, z1, nx1, 0, nz1, u1, 1.0f, static_cast<float>(gfx::Part::Print), ao1},
                     {x0, -half_h, z0, nx0, 0, nz0, u0, 1.0f, static_cast<float>(gfx::Part::Print), ao0},
                     {x0, half_h, z0, nx0, 0, nz0, u0, 0.0f, static_cast<float>(gfx::Part::Print), ao0},
                     {x1, half_h, z1, nx1, 0, nz1, u1, 0.0f, static_cast<float>(gfx::Part::Print), ao1});
        }

        // Top & bottom cream paper thickness ribbons (Part::Paper).
        const float xl = std::min(x0, x1);
        const float xr = std::max(x0, x1);
        const float zl = x0 < x1 ? z0 : z1;
        const float zr = x0 < x1 ? z1 : z0;
        const float p_part = static_cast<float>(gfx::Part::Paper);
        // Top (+y)
        PushQuad(out,
                 {xl, half_h, zl, 0, 1, 0, 0, 0, p_part, 0.90f},
                 {xr, half_h, zr, 0, 1, 0, 1, 0, p_part, 0.90f},
                 {xr, half_h, back_z, 0, 1, 0, 1, 1, p_part, 0.84f},
                 {xl, half_h, back_z, 0, 1, 0, 0, 1, p_part, 0.84f});
        // Bottom (-y)
        PushQuad(out,
                 {xl, -half_h, back_z, 0, -1, 0, 0, 0, p_part, 0.82f},
                 {xr, -half_h, back_z, 0, -1, 0, 1, 0, p_part, 0.82f},
                 {xr, -half_h, zr, 0, -1, 0, 1, 1, p_part, 0.88f},
                 {xl, -half_h, zl, 0, -1, 0, 0, 1, p_part, 0.88f});
    }

    // 2. Outer fore-edge page stack wall (Part::Paper).
    const auto [ex, ez] = pos_front(1.0f);
    const float p_part = static_cast<float>(gfx::Part::Paper);
    if (!left_half) {
        PushQuad(out,
                 {ex, -half_h, ez, 1, 0, 0, 0, 1, p_part, 0.90f},
                 {ex, -half_h, back_z, 1, 0, 0, 1, 1, p_part, 0.84f},
                 {ex, half_h, back_z, 1, 0, 0, 1, 0, p_part, 0.84f},
                 {ex, half_h, ez, 1, 0, 0, 0, 0, p_part, 0.90f});
    } else {
        PushQuad(out,
                 {ex, -half_h, back_z, -1, 0, 0, 0, 1, p_part, 0.84f},
                 {ex, -half_h, ez, -1, 0, 0, 1, 1, p_part, 0.90f},
                 {ex, half_h, ez, -1, 0, 0, 1, 0, p_part, 0.90f},
                 {ex, half_h, back_z, -1, 0, 0, 0, 0, p_part, 0.84f});
    }

    // 3. Back cover underside (Part::CartonBack) facing -z so 360 deg spinning reveals back & front covers!
    const float x_left = left_half ? -w : 0.0f;
    const float x_right = left_half ? 0.0f : w;
    const float b_part = static_cast<float>(gfx::Part::CartonBack);
    // Looking from behind (-z), left-to-right on screen is +x -> -x.
    PushQuad(out,
             {x_right, -half_h, back_z, 0, 0, -1, 0.0f, 1.0f, b_part, 0.95f},
             {x_left, -half_h, back_z, 0, 0, -1, 1.0f, 1.0f, b_part, 0.95f},
             {x_left, half_h, back_z, 0, 0, -1, 1.0f, 0.0f, b_part, 0.95f},
             {x_right, half_h, back_z, 0, 0, -1, 0.0f, 0.0f, b_part, 0.95f});

    // 4. Center spine fold bar + staples on the back side of the spine (only once on left half).
    if (left_half) {
        gfx::AddBox(out, 0.012f, 1.0f, 0.008f, gfx::Part::CartonSpine, 0.0f, 0.0f, back_z - 0.003f, 0.85f);
        for (const float sy : {-0.24f, 0.24f}) {
            gfx::AddBox(out, 0.005f, 0.070f, 0.006f, gfx::Part::Steel, 0.0f, sy, back_z - 0.007f, 0.94f);
        }
    }
}

// Builds an animated 3D curved paper sheet turning smoothly across the center spine (x = 0).
// `progress` in [0..1]: 0 = resting flat on the right side, 1 = resting flat on the left side.
// Front side (Part::Print) = departing right page; Back side (Part::CartonBack) = arriving left page.
void BuildTurningPageMesh(std::vector<gfx::MeshVertex>& out, float page_w, float progress,
                          float base_z) {
    out.clear();
    const float w = std::clamp(page_w, 0.45f, 1.35f);
    const float t = std::clamp(progress, 0.0f, 1.0f);
    const int cols = 18;
    const int rows = 4;
    const float half_h = 0.5f;

    struct Pt {
        float x, y, z;
        float nx, ny, nz;
        float u, v, ao;
    };
    std::vector<Pt> grid(static_cast<std::size_t>((cols + 1) * (rows + 1)));
    const auto at = [&](int r, int c) -> Pt& {
        return grid[static_cast<std::size_t>(r * (cols + 1) + c)];
    };

    const float lift_env = std::sin(PI * t);
    for (int r = 0; r <= rows; ++r) {
        const float v = static_cast<float>(r) / static_cast<float>(rows); // 0 = top, 1 = bottom
        const float y = half_h - v * 1.0f;
        // Subtle corner peel lag near bottom corner so the page turns with organic paper flex!
        const float corner_lag = (1.0f - v) * 0.06f * lift_env;
        for (int c = 0; c <= cols; ++c) {
            const float u = static_cast<float>(c) / static_cast<float>(cols); // 0 = spine, 1 = outer edge
            // Inner spine leads outer edge slightly to form a supple paper arc.
            const float local_t = std::clamp(t * 1.24f - u * 0.24f - corner_lag, 0.0f, 1.0f);
            const float theta = local_t * PI; // 0 = +x, PI/2 = +z, PI = -x
            const float radius = u * w;
            const float curl_z = 0.036f * lift_env * std::sin(PI * u);
            const float x = radius * std::cos(theta);
            const float z = base_z + radius * std::sin(theta) + curl_z;
            const float ao = 0.62f + 0.38f * std::clamp(u / 0.16f, 0.0f, 1.0f);
            at(r, c) = {x, y, z, 0, 0, 1, u, v, ao};
        }
    }

    // Compute smooth per-vertex normals from neighboring grid points.
    for (int r = 0; r <= rows; ++r) {
        for (int c = 0; c <= cols; ++c) {
            const Pt& cl = at(r, std::max(0, c - 1));
            const Pt& cr = at(r, std::min(cols, c + 1));
            const Pt& rt = at(std::max(0, r - 1), c);
            const Pt& rb = at(std::min(rows, r + 1), c);
            // Tangent along +u (cr - cl), tangent along +y (rt - rb)
            const float ux = cr.x - cl.x, uy = cr.y - cl.y, uz = cr.z - cl.z;
            const float vx = rt.x - rb.x, vy = rt.y - rb.y, vz = rt.z - rb.z;
            // Front normal = u_dir x y_dir (points +z when u=+x, y=+y)
            float nx = uy * vz - uz * vy;
            float ny = uz * vx - ux * vz;
            float nz = ux * vy - uy * vx;
            const float len = std::max(1e-5f, std::sqrt(nx * nx + ny * ny + nz * nz));
            at(r, c).nx = nx / len;
            at(r, c).ny = ny / len;
            at(r, c).nz = nz / len;
        }
    }

    const float front_part = static_cast<float>(gfx::Part::Print);
    const float back_part = static_cast<float>(gfx::Part::CartonBack);
    for (int r = 0; r < rows; ++r) {
        for (int c = 0; c < cols; ++c) {
            const Pt& tl = at(r, c);
            const Pt& tr = at(r, c + 1);
            const Pt& bl = at(r + 1, c);
            const Pt& br = at(r + 1, c + 1);
            // Front face (CCW when looking down +normal): bl -> br -> tr -> tl
            PushQuad(out,
                     {bl.x, bl.y, bl.z, bl.nx, bl.ny, bl.nz, bl.u, bl.v, front_part, bl.ao},
                     {br.x, br.y, br.z, br.nx, br.ny, br.nz, br.u, br.v, front_part, br.ao},
                     {tr.x, tr.y, tr.z, tr.nx, tr.ny, tr.nz, tr.u, tr.v, front_part, tr.ao},
                     {tl.x, tl.y, tl.z, tl.nx, tl.ny, tl.nz, tl.u, tl.v, front_part, tl.ao});
            // Back face (opposite winding & flipped normal, U mirrored 1-u so left page reads L->R!)
            PushQuad(out,
                     {br.x, br.y, br.z, -br.nx, -br.ny, -br.nz, 1.0f - br.u, br.v, back_part, br.ao},
                     {bl.x, bl.y, bl.z, -bl.nx, -bl.ny, -bl.nz, 1.0f - bl.u, bl.v, back_part, bl.ao},
                     {tl.x, tl.y, tl.z, -tl.nx, -tl.ny, -tl.nz, 1.0f - tl.u, tl.v, back_part, tl.ao},
                     {tr.x, tr.y, tr.z, -tr.nx, -tr.ny, -tr.nz, 1.0f - tr.u, tr.v, back_part, tr.ao});
        }
    }
}

struct RenderedInbox {
    struct Done {
        int page = -1;
        std::uint64_t generation = 0;
        Result<gfx::ImageData> image = Status::Fail("");
    };
    std::mutex mutex;
    std::deque<Done> done;
};

struct SearchInbox {
    std::mutex mutex;
    bool finished = false;
    std::vector<library::ManualCandidate> results;
};

struct DownloadInbox {
    std::mutex mutex;
    bool finished = false;
    std::uint64_t received = 0;
    std::uint64_t total = 0;
    Result<library::LocalManual> result = Status::Fail("");
};

class ReaderPill final : public ui::Node {
public:
    ReaderPill(std::string text, bool accent = false) : text_(std::move(text)), accent_(accent) {
        focusable = true;
        chrome = true;
        label = text_;
        height = 40.0f;
    }
    void SetText(std::string t) {
        text_ = std::move(t);
        label = text_;
    }
    float FocusRadius(const ui::Theme&) const override {
        return rect.h * 0.5f;
    }

protected:
    ui::Size MeasureContent(ui::Context& ctx) override {
        const float sz = std::max(13.0f, ctx.theme->text_small + 1.0f);
        return {std::max(46.0f, ctx.Text().Measure(text_, sz, gfx::FONT_BOLD) + 24.0f), height};
    }
    void DrawContent(ui::Context& ctx) override {
        const ui::Theme& theme = *ctx.theme;
        const gfx::Color fill = accent_ ? theme.accent.WithAlpha(focused ? 0.96f : 0.84f)
                                        : (focused ? theme.panel_strong : theme.panel);
        ctx.canvas->FillRect(rect, fill, rect.h * 0.5f);
        if (!accent_) {
            ctx.canvas->StrokeRect(rect, theme.fg.WithAlpha(0.18f), 1.0f, rect.h * 0.5f);
        }
        const float sz = std::max(13.0f, theme.text_small + 1.0f);
        const float tw = ctx.Text().Measure(text_, sz, gfx::FONT_BOLD);
        ctx.canvas->DrawText(text_, rect.CenterX() - tw * 0.5f, rect.CenterY() - sz * 0.62f, sz,
                             theme.fg, gfx::FONT_BOLD);
    }

private:
    std::string text_;
    bool accent_ = false;
};

class ManualReaderScreen final : public ui::Page {
public:
    ~ManualReaderScreen() override {
        CancelJobs();
        ClearTextures();
    }

    bool Immersive() const override {
        return !browser_mode_ && manual_.has_value();
    }

    std::vector<ui::Hint> Hints() const override {
        if (browser_mode_ || !manual_) {
            return {{input::Nav::Confirm, "Select"}, {input::Nav::Back, "Back"}};
        }
        return {{input::Nav::Left, "Prev Page"},
                {input::Nav::Right, "Next Page"},
                {input::Nav::ShoulderL, "Zoom -"},
                {input::Nav::ShoulderR, "Zoom +"},
                {input::Nav::Back, "Back"}};
    }

    void Build() override {
        const std::string id = Param("id");
        if (id != game_id_) {
            CancelJobs();
            ClearTextures();
            game_id_ = id;
            game_ = Svc().library->Find(id);
            manual_.reset();
            page_count_ = 0;
            spread_ = 0;
            turning_ = false;
            browser_mode_ = false;
            search_started_ = false;
            candidates_.clear();
            if (game_) {
                if (auto found = library::FindLocalManual(Svc().data_dir, *game_)) {
                    OpenLocalManual(*found);
                } else {
                    browser_mode_ = true;
                }
            }
        }

        if (!game_) {
            ui::Node* content = BuildLevelFrame(*this, "Game Manual");
            content->Emplace<ui::Label>("Game not found in library.");
            return;
        }

        if (browser_mode_ || !manual_) {
            BuildBrowserUi();
        } else {
            BuildReaderUi();
        }
    }

    void Update(ui::Context& ctx) override {
        // 1. Poll online manual search job.
        if (search_inbox_) {
            bool done = false;
            std::vector<library::ManualCandidate> found;
            {
                std::lock_guard lock(search_inbox_->mutex);
                if (search_inbox_->finished) {
                    done = true;
                    found = std::move(search_inbox_->results);
                }
            }
            if (done) {
                search_inbox_.reset();
                search_job_.reset();
                candidates_ = std::move(found);
                if (browser_mode_) {
                    Rebuild();
                }
            }
        }

        // 2. Poll PDF download job.
        if (dl_inbox_) {
            bool done = false;
            std::uint64_t rec = 0, tot = 0;
            Result<library::LocalManual> res = Status::Fail("");
            {
                std::lock_guard lock(dl_inbox_->mutex);
                rec = dl_inbox_->received;
                tot = dl_inbox_->total;
                if (dl_inbox_->finished) {
                    done = true;
                    res = std::move(dl_inbox_->result);
                }
            }
            if (done) {
                dl_inbox_.reset();
                dl_job_.reset();
                GetStage().SetNote("");
                if (res) {
                    GetStage().Toast("Manual ready", 2.5f);
                    browser_mode_ = false;
                    OpenLocalManual(*res);
                    Rebuild();
                    return;
                }
                GetStage().Toast("Download failed: " + res.error(), 4.5f);
            } else {
                const float frac = tot > 0 ? static_cast<float>(rec) / static_cast<float>(tot) : -1.0f;
                const std::string msg =
                    tot > 0 ? std::format("Downloading manual {}%", static_cast<int>(frac * 100.0f))
                            : std::format("Downloading manual ({})…", FormatBytes(rec));
                GetStage().SetNote(msg, frac);
            }
        }

        if (browser_mode_ || !manual_) {
            return;
        }

        // 3. Upload decoded PDF pages to GPU texture cache.
        PumpPages();
        PreloadAroundSpread();

        // 4. Right analog stick spins the 3D manual smoothly; L2/R2 zoom!
        if (Svc().input != nullptr && Svc().input->PadCount() > 0) {
            const input::PadState& pad = Svc().input->Pad(0);
            if (pad.connected) {
                if (std::hypot(pad.rx, pad.ry) > 0.16f) {
                    yaw_ += pad.rx * 2.8f * ctx.dt;
                    pitch_ = std::clamp(pitch_ + pad.ry * 1.9f * ctx.dt, -MAX_PITCH, MAX_PITCH);
                    target_yaw_ = yaw_;
                    target_pitch_ = pitch_;
                }
                if (pad.rt > 0.25f) {
                    target_zoom_ = std::clamp(target_zoom_ + pad.rt * 1.4f * ctx.dt, MIN_ZOOM, MAX_ZOOM);
                }
                if (pad.lt > 0.25f) {
                    target_zoom_ = std::clamp(target_zoom_ - pad.lt * 1.4f * ctx.dt, MIN_ZOOM, MAX_ZOOM);
                }
            }
        }

        // 5. Smooth camera interpolation & 3D page-turn physics.
        if (!dragging_spin_) {
            yaw_ = ui::Approach(yaw_, target_yaw_, ctx.dt, 10.0f);
            pitch_ = ui::Approach(pitch_, target_pitch_, ctx.dt, 10.0f);
        }
        zoom_ = ui::Approach(zoom_, target_zoom_, ctx.dt, 10.0f);
        if (zoom_ <= 1.06f) {
            pan_x_ = ui::Approach(pan_x_, 0.0f, ctx.dt, 10.0f);
            pan_y_ = ui::Approach(pan_y_, 0.0f, ctx.dt, 10.0f);
        }

        if (turning_ && !dragging_page_) {
            turn_t_ += turn_vel_ * ctx.dt;
            if (turn_t_ >= 1.0f) {
                spread_ = turn_to_spread_;
                turning_ = false;
                turn_t_ = 0.0f;
                UpdatePageCounterLabel();
            } else if (turn_t_ <= 0.0f) {
                turning_ = false;
                turn_t_ = 0.0f;
            }
        }
    }

    bool OnNav(input::Nav nav) override {
        if (browser_mode_ || !manual_) {
            return false;
        }
        switch (nav) {
        case input::Nav::Right:
            TurnBy(+1);
            return true;
        case input::Nav::Left:
            TurnBy(-1);
            return true;
        case input::Nav::ShoulderR:
            target_zoom_ = std::clamp(target_zoom_ + 0.35f, MIN_ZOOM, MAX_ZOOM);
            return true;
        case input::Nav::ShoulderL:
            target_zoom_ = std::clamp(target_zoom_ - 0.35f, MIN_ZOOM, MAX_ZOOM);
            return true;
        case input::Nav::Option:
            ResetView();
            return true;
        case input::Nav::Back:
            GetStage().Pop();
            return true;
        default:
            return false;
        }
    }

    bool OnEvent(const input::Event& event) override {
        if (browser_mode_ || !manual_) {
            return false;
        }
        using Type = input::Event::Type;
        const float scale = Svc().canvas ? Svc().canvas->Scale() : 1.0f;
        const float x = event.x / scale;
        const float y = event.y / scale;

        if (event.type == Type::Wheel && stage_rect_.Contains(x, y)) {
            target_zoom_ = std::clamp(target_zoom_ + event.y * 0.16f, MIN_ZOOM, MAX_ZOOM);
            return true;
        }

        // Two-finger pinch-to-zoom on touchscreens.
        if (event.type == Type::FingerDown || event.type == Type::FingerMove ||
            event.type == Type::FingerUp) {
            if (event.type == Type::FingerDown && stage_rect_.Contains(x, y)) {
                touch_fingers_[event.finger] = {x, y};
                if (touch_fingers_.size() == 2) {
                    auto it = touch_fingers_.begin();
                    const auto p0 = it->second;
                    ++it;
                    const auto p1 = it->second;
                    pinch_start_dist_ = std::max(20.0f, std::hypot(p1.first - p0.first, p1.second - p0.second));
                    pinch_start_zoom_ = target_zoom_;
                    ptr_down_ = false;
                    dragging_spin_ = false;
                    dragging_page_ = false;
                    return true;
                }
            } else if (event.type == Type::FingerMove && touch_fingers_.contains(event.finger)) {
                touch_fingers_[event.finger] = {x, y};
                if (touch_fingers_.size() == 2 && pinch_start_dist_ > 1.0f) {
                    auto it = touch_fingers_.begin();
                    const auto p0 = it->second;
                    ++it;
                    const auto p1 = it->second;
                    const float dist = std::hypot(p1.first - p0.first, p1.second - p0.second);
                    target_zoom_ =
                        std::clamp(pinch_start_zoom_ * (dist / pinch_start_dist_), MIN_ZOOM, MAX_ZOOM);
                    return true;
                }
            } else if (event.type == Type::FingerUp) {
                touch_fingers_.erase(event.finger);
                if (touch_fingers_.size() < 2) {
                    pinch_start_dist_ = 0.0f;
                }
            }
            return false;
        }

        if (event.type == Type::PointerDown) {
            if (!stage_rect_.Contains(x, y)) {
                return false;
            }
            ptr_down_ = true;
            ptr_start_x_ = ptr_last_x_ = x;
            ptr_start_y_ = ptr_last_y_ = y;
            dragging_spin_ = false;
            dragging_page_ = false;
            return true;
        }

        if (event.type == Type::PointerMove && ptr_down_) {
            const float dx = x - ptr_last_x_;
            const float dy = y - ptr_last_y_;
            ptr_last_x_ = x;
            ptr_last_y_ = y;

            if (!dragging_spin_ && !dragging_page_ &&
                std::hypot(x - ptr_start_x_, y - ptr_start_y_) > 8.0f) {
                const bool horiz = std::fabs(x - ptr_start_x_) > std::fabs(y - ptr_start_y_) * 1.15f;
                if (page_drag_mode_ && horiz && zoom_ <= 1.15f) {
                    // Direct interactive 3D page bend following the user's finger!
                    const int dir = (x < ptr_start_x_) ? +1 : -1;
                    if (CanTurn(dir)) {
                        dragging_page_ = true;
                        turning_ = true;
                        turn_from_spread_ = spread_;
                        turn_to_spread_ = spread_ + dir;
                        turn_dir_ = dir;
                        turn_t_ = 0.02f;
                    } else {
                        dragging_spin_ = true;
                    }
                } else {
                    dragging_spin_ = true;
                }
            }

            if (dragging_page_) {
                const float span = std::max(140.0f, stage_rect_.w * 0.55f);
                const float delta = (turn_dir_ > 0) ? (ptr_start_x_ - x) / span
                                                    : (x - ptr_start_x_) / span;
                turn_t_ = std::clamp(delta, 0.01f, 0.99f);
            } else if (dragging_spin_) {
                if (zoom_ > 1.18f && page_drag_mode_) {
                    const float lim_x = stage_rect_.w * 0.45f * (zoom_ - 1.0f);
                    const float lim_y = stage_rect_.h * 0.45f * (zoom_ - 1.0f);
                    pan_x_ = std::clamp(pan_x_ + dx, -lim_x, lim_x);
                    pan_y_ = std::clamp(pan_y_ + dy, -lim_y, lim_y);
                } else {
                    const float sens = 1.0f / std::max(110.0f, std::min(stage_rect_.w, stage_rect_.h) * 0.42f);
                    yaw_ += dx * sens * 2.6f;
                    pitch_ = std::clamp(pitch_ + dy * sens * 1.8f, -MAX_PITCH, MAX_PITCH);
                    target_yaw_ = yaw_;
                    target_pitch_ = pitch_;
                }
            }
            return true;
        }

        if (event.type == Type::PointerUp && ptr_down_) {
            ptr_down_ = false;
            if (dragging_page_) {
                dragging_page_ = false;
                if (turn_t_ >= 0.30f) {
                    turn_vel_ = 3.2f; // finish turning smoothly
                } else {
                    turn_vel_ = -3.6f; // spring gently back
                }
                return true;
            }
            if (dragging_spin_) {
                dragging_spin_ = false;
                return true;
            }
            // Quick tap near left/right edge flips page cleanly!
            const float rel_x = (x - stage_rect_.x) / std::max(1.0f, stage_rect_.w);
            if (rel_x < 0.24f) {
                TurnBy(-1);
                return true;
            }
            if (rel_x > 0.76f) {
                TurnBy(+1);
                return true;
            }
            return true;
        }
        return false;
    }

    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        if (browser_mode_ || !manual_) {
            ui::Page::Draw(ctx, area);
            return;
        }

        gfx::Canvas& canvas = *ctx.canvas;
        const ui::Theme& theme = *ctx.theme;
        const Services::SafePadding safe = SafeMargins();

        // Rich studio backdrop for 3D manual inspection.
        canvas.FillRect(area, gfx::Color::Rgb(0x11141B));
        for (int i = 0; i < 10; ++i) {
            const float t = static_cast<float>(i) / 10.0f;
            canvas.FillRect({area.x, area.y + area.h * (0.55f + 0.45f * t), area.w, area.h * 0.05f},
                            gfx::Color{6, 8, 12, static_cast<std::uint8_t>(22 + i * 10)});
        }

        const float top_h = std::max(54.0f, safe.top + 48.0f);
        const float bot_h = 56.0f + safe.bottom;
        stage_rect_ = {area.x, area.y + top_h, area.w,
                       std::max(120.0f, area.h - top_h - bot_h)};

        DrawManual3D(ctx, stage_rect_);

        // Subtle interactive hint caption above bottom bar.
        const std::string hint =
            page_drag_mode_
                ? (zoom_ > 1.18f ? "Drag to pan · Tap Spin 3D to rotate"
                                 : "Swipe page to flip · Right stick or Spin 3D to rotate 360\xC2\xB0")
                : "Drag anywhere to spin 360\xC2\xB0 · Tap edges or < > to turn pages";
        const float hsz = std::max(11.0f, theme.text_small - 1.0f);
        const std::string elided = ctx.Text().Elide(hint, hsz, area.w - 24.0f);
        const float hw = ctx.Text().Measure(elided, hsz);
        canvas.DrawText(elided, area.CenterX() - hw * 0.5f, stage_rect_.Bottom() - hsz - 8.0f, hsz,
                        gfx::Color{210, 218, 232, 165});

        ui::Page::Draw(ctx, area);
    }

private:
    int LastSpread() const {
        if (page_count_ <= 1) return 0;
        // Spread 0 = closed front cover (p0).
        // Spreads 1..open_count = open pairs (p1|p2), (p3|p4)...
        // Last spread = closed back cover (p[N-1]).
        const int open_spreads = (page_count_ - 1) / 2;
        return open_spreads + 1;
    }

    bool IsClosedSpread(int s) const {
        return s <= 0 || s >= LastSpread();
    }

    std::pair<int, int> SpreadPages(int s) const {
        if (page_count_ <= 0) return {-1, -1};
        if (s <= 0) return {-1, 0};
        if (s >= LastSpread()) return {page_count_ - 1, -1};
        const int left = 2 * s - 1;
        const int right = (2 * s < page_count_) ? 2 * s : -1;
        return {left, right};
    }

    bool CanTurn(int dir) const {
        const int next = spread_ + dir;
        return next >= 0 && next <= LastSpread();
    }

    void TurnBy(int dir) {
        if (turning_) {
            // Snap current turn immediately so rapid taps feel instant!
            spread_ = turn_to_spread_;
            turning_ = false;
            turn_t_ = 0.0f;
        }
        if (!CanTurn(dir)) {
            return;
        }
        turn_from_spread_ = spread_;
        turn_to_spread_ = spread_ + dir;
        turn_dir_ = dir;
        turn_t_ = 0.01f;
        turn_vel_ = 2.65f;
        turning_ = true;
        UpdatePageCounterLabel();
    }

    void ResetView() {
        target_yaw_ = 0.0f;
        target_pitch_ = 0.0f;
        target_zoom_ = 1.0f;
        pan_x_ = 0.0f;
        pan_y_ = 0.0f;
    }

    void CancelJobs() {
        if (search_job_) {
            search_job_->Cancel();
            search_job_.reset();
        }
        if (dl_job_) {
            dl_job_->Cancel();
            dl_job_.reset();
        }
        if (Svc().stage) {
            GetStage().SetNote("");
        }
        ++render_gen_;
    }

    void ClearTextures() {
        if (Svc().textures) {
            for (const std::string& key : uploaded_keys_) {
                Svc().textures->Forget(key);
            }
        }
        uploaded_keys_.clear();
        requested_pages_.clear();
        ready_pages_.clear();
    }

    std::string PageTexKey(int page) const {
        return std::format("manual_page:{}:{}:{}", game_id_, render_gen_, page);
    }

    void OpenLocalManual(const library::LocalManual& m) {
        ClearTextures();
        manual_ = m;
        page_count_ = m.page_count;
        aspect_ = std::clamp(m.aspect, 0.48f, 1.35f);
        if (page_count_ <= 0) {
            if (auto info = pal::InspectPdf(m.pdf_path)) {
                page_count_ = info->page_count;
                aspect_ = std::clamp(info->first_page_aspect, 0.48f, 1.35f);
                manual_->page_count = page_count_;
                manual_->aspect = aspect_;
            } else {
                page_count_ = 1;
            }
        }
        spread_ = 0;
        turning_ = false;
        yaw_ = target_yaw_ = -0.22f; // inviting slight 3D studio angle on open!
        pitch_ = target_pitch_ = 0.06f;
        zoom_ = target_zoom_ = 1.0f;
        pan_x_ = pan_y_ = 0.0f;
        page_inbox_ = std::make_shared<RenderedInbox>();
        RebuildMeshes();
    }

    void RebuildMeshes() {
        const float thick = std::clamp(0.022f + static_cast<float>(page_count_) * 0.0008f, 0.024f, 0.072f);
        std::vector<gfx::MeshVertex> verts;
        BuildClosedManualMesh(verts, aspect_, thick);
        closed_mesh_.Set(verts);
        last_built_spread_ = -1;
    }

    void EnsureOpenMeshesForSpread(int s) {
        if (last_built_spread_ == s) {
            return;
        }
        last_built_spread_ = s;
        const float total_thick = std::clamp(0.022f + static_cast<float>(page_count_) * 0.0008f, 0.024f, 0.072f);
        const float frac = LastSpread() > 1 ? static_cast<float>(s) / static_cast<float>(LastSpread()) : 0.5f;
        const float left_t = std::max(0.010f, total_thick * frac);
        const float right_t = std::max(0.010f, total_thick * (1.0f - frac));
        std::vector<gfx::MeshVertex> verts;
        BuildOpenHalfMesh(verts, aspect_, true, left_t);
        left_half_mesh_.Set(verts);
        BuildOpenHalfMesh(verts, aspect_, false, right_t);
        right_half_mesh_.Set(verts);
    }

    void RequestPage(int page) {
        if (!manual_ || page < 0 || page >= page_count_ || Svc().jobs == nullptr) {
            return;
        }
        if (ready_pages_.contains(page) || requested_pages_.contains(page)) {
            return;
        }
        requested_pages_.insert(page);
        const std::filesystem::path pdf_path = manual_->pdf_path;
        const std::uint64_t gen = render_gen_;
        auto inbox = page_inbox_;
        Svc().jobs->Run("render manual page", [pdf_path, page, gen, inbox](Job&) {
            pal::PdfRenderOptions opts;
            opts.max_side = 1280;
            opts.transparent_background = false;
            Result<gfx::ImageData> out = Status::Fail("failed");
            if (auto rendered = pal::RenderPdfPage(pdf_path, page, opts)) {
                if (!rendered->rgba.empty() && rendered->width > 0 && rendered->height > 0) {
                    gfx::ImageData img;
                    img.width = rendered->width;
                    img.height = rendered->height;
                    img.rgba = std::move(rendered->rgba);
                    out = std::move(img);
                } else if (!rendered->encoded_image.empty()) {
                    out = gfx::DecodeImage(rendered->encoded_image.data(), rendered->encoded_image.size());
                    if (out) {
                        gfx::ShrinkImage(*out, 1280);
                    }
                }
            }
            std::lock_guard lock(inbox->mutex);
            inbox->done.push_back({page, gen, std::move(out)});
            return Status{};
        });
    }

    void PumpPages() {
        if (!page_inbox_ || !Svc().textures) {
            return;
        }
        for (int budget = 3; budget > 0; --budget) {
            RenderedInbox::Done item;
            {
                std::lock_guard lock(page_inbox_->mutex);
                if (page_inbox_->done.empty()) {
                    break;
                }
                item = std::move(page_inbox_->done.front());
                page_inbox_->done.pop_front();
            }
            if (item.generation != render_gen_) {
                continue;
            }
            requested_pages_.erase(item.page);
            if (item.image) {
                const std::string key = PageTexKey(item.page);
                Svc().textures->Put(key, *item.image);
                uploaded_keys_.insert(key);
                ready_pages_.insert(item.page);
            }
        }
    }

    void PreloadAroundSpread() {
        if (page_count_ <= 0) return;
        RequestPage(0);
        if (page_count_ > 1) {
            RequestPage(page_count_ - 1);
        }
        for (int ds = -2; ds <= 2; ++ds) {
            const int s = std::clamp(spread_ + ds, 0, LastSpread());
            const auto [l, r] = SpreadPages(s);
            if (l >= 0) RequestPage(l);
            if (r >= 0) RequestPage(r);
        }
    }

    gfx::Texture PageTexture(int page) const {
        if (page < 0 || page >= page_count_ || !ready_pages_.contains(page) || !Svc().textures) {
            return {};
        }
        return Svc().textures->Get(PageTexKey(page), 1280);
    }

    void DrawManual3D(ui::Context& ctx, const gfx::Rect& area) {
        gfx::Renderer3D* renderer = ShelfRenderer();
        gfx::Canvas& canvas = *ctx.canvas;
        if (!renderer) {
            // Flat 2D fallback if 3D renderer unavailable.
            const auto [lp, rp] = SpreadPages(spread_);
            const gfx::Texture lt = PageTexture(lp);
            const gfx::Texture rt = PageTexture(rp);
            if (lt && rt) {
                const float half = area.w * 0.48f;
                canvas.DrawImage(gfx::FitRect(lt.width, lt.height, {area.x + 8, area.y + 8, half, area.h - 16}), lt);
                canvas.DrawImage(gfx::FitRect(rt.width, rt.height, {area.CenterX() + 4, area.y + 8, half, area.h - 16}), rt);
            } else if (rt || lt) {
                const gfx::Texture t = rt ? rt : lt;
                canvas.DrawImage(gfx::FitRect(t.width, t.height, area.Inset(16)), t);
            }
            return;
        }

        const int show_spread = turning_ ? turn_from_spread_ : spread_;
        const bool is_closed_now = !turning_ && IsClosedSpread(spread_);
        const float spread_width_units = is_closed_now ? aspect_ : (aspect_ * 2.0f);

        // Fit the manual generously inside `area`, scaled by `zoom_`.
        const float fit_h = std::min(area.h * 0.84f, (area.w * 0.90f) / std::max(0.5f, spread_width_units));
        const float book_h = std::max(120.0f, fit_h * zoom_);
        const float cx = area.CenterX() + pan_x_;
        const float cy = area.CenterY() + pan_y_;

        // Soft studio table shadow beneath the floating manual.
        const float shadow_w = book_h * spread_width_units * 0.86f;
        const float shadow_y = cy + book_h * 0.54f;
        for (int i = 0; i < 3; ++i) {
            const float sw = shadow_w * (0.85f + 0.14f * i);
            const float sh = 14.0f + 8.0f * i;
            canvas.FillRect({cx - sw * 0.5f, shadow_y - sh * 0.5f, sw, sh},
                            gfx::Color{0, 0, 0, static_cast<std::uint8_t>(55 - i * 16)}, sh * 0.5f);
        }

        const gfx::Mat4 root_mat =
            gfx::Mat4::Translate(cx, cy, 0.0f) * gfx::Mat4::Scale(1.0f, -1.0f, 1.0f) *
            gfx::Mat4::RotateY(yaw_) * gfx::Mat4::RotateX(pitch_) *
            gfx::Mat4::Scale(book_h, book_h, book_h);

        renderer->Begin(canvas, area, 0.0f, cy);

        if (is_closed_now) {
            // Closed front cover (spread 0) or closed back cover (last spread, rotated 180 deg).
            const bool back_side = spread_ >= LastSpread() && page_count_ >= 2;
            gfx::Material mat;
            mat.shell = gfx::Color{242, 238, 228, 255};
            mat.light = 1.0f;
            mat.env_strength = 0.22f;
            mat.cover = PageTexture(0);
            if (page_count_ >= 2) {
                mat.back_art = PageTexture(page_count_ - 1);
            }
            const gfx::Mat4 m = back_side ? (root_mat * gfx::Mat4::RotateY(PI)) : root_mat;
            renderer->Draw(closed_mesh_, m, mat, false);
            renderer->End(canvas);
            return;
        }

        // Open 2-page spread (or animated turn between spreads / covers!).
        const int active_s = std::clamp(show_spread, 1, std::max(1, LastSpread() - 1));
        EnsureOpenMeshesForSpread(active_s);

        int base_left_page = -1;
        int base_right_page = -1;
        int turn_front_page = -1;
        int turn_back_page = -1;
        float sheet_progress = 0.0f;

        if (!turning_) {
            const auto [lp, rp] = SpreadPages(spread_);
            base_left_page = lp;
            base_right_page = rp;
        } else if (turn_dir_ > 0) {
            // Turning forward (from right -> left):
            // Left static half shows `from`'s left page; right static half reveals `to`'s right page;
            // Turning sheet front = `from`'s right page, back = `to`'s left page!
            const auto [fl, fr] = SpreadPages(turn_from_spread_);
            const auto [tl, tr] = SpreadPages(turn_to_spread_);
            base_left_page = fl;
            base_right_page = tr;
            turn_front_page = fr;
            turn_back_page = tl;
            sheet_progress = turn_t_;
        } else {
            // Turning backward (from left -> right):
            // Left static half reveals `to`'s left page; right static half shows `from`'s right page;
            // Turning sheet moves from left (1) -> right (0): front = `to`'s right, back = `from`'s left!
            const auto [fl, fr] = SpreadPages(turn_from_spread_);
            const auto [tl, tr] = SpreadPages(turn_to_spread_);
            base_left_page = tl;
            base_right_page = fr;
            turn_front_page = tr;
            turn_back_page = fl;
            sheet_progress = 1.0f - turn_t_;
        }

        // Draw left half (when there is a left page on the table).
        if (base_left_page >= 0) {
            gfx::Material lm;
            lm.shell = gfx::Color{242, 238, 228, 255};
            lm.light = 1.0f;
            lm.env_strength = 0.20f;
            lm.cover = PageTexture(base_left_page);
            lm.back_art = PageTexture(0); // front cover shows on underside of left half when spun 360 deg!
            renderer->Draw(left_half_mesh_, root_mat, lm, false);
        }

        // Draw right half (when there is a right page on the table).
        if (base_right_page >= 0) {
            gfx::Material rm;
            rm.shell = gfx::Color{242, 238, 228, 255};
            rm.light = 1.0f;
            rm.env_strength = 0.20f;
            rm.cover = PageTexture(base_right_page);
            if (page_count_ >= 2) {
                rm.back_art = PageTexture(page_count_ - 1); // back cover shows on underside of right half!
            }
            renderer->Draw(right_half_mesh_, root_mat, rm, false);
        }

        // Draw curved 3D turning paper sheet!
        if (turning_) {
            const float total_thick =
                std::clamp(0.022f + static_cast<float>(page_count_) * 0.0008f, 0.024f, 0.072f);
            std::vector<gfx::MeshVertex> tverts;
            BuildTurningPageMesh(tverts, aspect_, sheet_progress, total_thick * 0.38f);
            turning_mesh_.Set(tverts);
            gfx::Material tm;
            tm.shell = gfx::Color{244, 240, 232, 255};
            tm.light = 1.0f;
            tm.env_strength = 0.20f;
            tm.cover = PageTexture(turn_front_page);
            tm.back_art = PageTexture(turn_back_page);
            renderer->Draw(turning_mesh_, root_mat, tm, false);
        }

        renderer->End(canvas);
    }

    void UpdatePageCounterLabel() {
        if (!page_pill_) return;
        const int s = turning_ ? turn_to_spread_ : spread_;
        if (page_count_ <= 0) {
            page_pill_->SetText("—");
        } else if (s <= 0) {
            page_pill_->SetText(std::format("Cover · 1/{}", page_count_));
        } else if (s >= LastSpread() && page_count_ >= 2) {
            page_pill_->SetText(std::format("Back · {}/{}", page_count_, page_count_));
        } else {
            const auto [l, r] = SpreadPages(s);
            if (r >= 0) {
                page_pill_->SetText(std::format("{}-{} / {}", l + 1, r + 1, page_count_));
            } else {
                page_pill_->SetText(std::format("{} / {}", l + 1, page_count_));
            }
        }
    }

    void BuildReaderUi() {
        page_pill_ = nullptr;
        mode_pill_ = nullptr;

        ui::Node& root = Root();
        root.axis = ui::Axis::Column;
        const Services::SafePadding safe = SafeMargins();
        root.pad_left = 10.0f + safe.left;
        root.pad_right = 10.0f + safe.right;
        root.pad_top = std::max(8.0f, safe.top + 4.0f);
        root.pad_bottom = std::max(8.0f, safe.bottom + 4.0f);

        // Top compact chrome bar: Back + Title + Find/Change Manual.
        ui::Node* top = root.Add(ui::MakeBox(ui::Axis::Row, 8));
        top->align = ui::Align::Center;
        top->height = 44.0f;
        auto* back = top->Emplace<ReaderPill>("< Back");
        back->id = "manual.back";
        back->on_activate = [this] { GetStage().Pop(); };

        auto* title = top->Emplace<ui::Label>(
            game_ ? game_->name : "Game Manual",
            std::max(15.0f, Svc().theme->text_body), gfx::FONT_BOLD);
        title->grow = 1;
        title->width = 0;

        auto* change = top->Emplace<ReaderPill>("Browse");
        change->id = "manual.browse";
        change->on_activate = [this] {
            browser_mode_ = true;
            StartOnlineSearchIfNeeded();
            Rebuild();
        };

        // Transparent spacer over the 3D manual canvas.
        ui::Node* spacer = root.Add(ui::MakeBox(ui::Axis::Column, 0));
        spacer->grow = 1;

        // Bottom touch controls bar: Prev | Page X/N | Next | Spin/Page | - | +
        ui::Node* bot = root.Add(ui::MakeBox(ui::Axis::Row, 6));
        bot->id = "manual.controls";
        bot->align = ui::Align::Center;
        bot->justify = ui::Align::Center;
        bot->height = 46.0f;

        auto* prev = bot->Emplace<ReaderPill>("<");
        prev->id = "manual.prev";
        prev->on_activate = [this] { TurnBy(-1); };

        page_pill_ = bot->Emplace<ReaderPill>("Cover");
        page_pill_->id = "manual.page";
        page_pill_->on_activate = [this] { ResetView(); };
        UpdatePageCounterLabel();

        auto* next = bot->Emplace<ReaderPill>(">");
        next->id = "manual.next";
        next->on_activate = [this] { TurnBy(+1); };

        mode_pill_ = bot->Emplace<ReaderPill>(page_drag_mode_ ? "Flip" : "Spin 3D", !page_drag_mode_);
        mode_pill_->id = "manual.mode";
        mode_pill_->on_activate = [this] {
            page_drag_mode_ = !page_drag_mode_;
            if (page_drag_mode_) {
                ResetView();
            }
            Rebuild();
        };

        auto* zout = bot->Emplace<ReaderPill>("-");
        zout->id = "manual.zoom_out";
        zout->on_activate = [this] {
            target_zoom_ = std::clamp(target_zoom_ - 0.35f, MIN_ZOOM, MAX_ZOOM);
        };

        auto* zin = bot->Emplace<ReaderPill>("+");
        zin->id = "manual.zoom_in";
        zin->on_activate = [this] {
            target_zoom_ = std::clamp(target_zoom_ + 0.35f, MIN_ZOOM, MAX_ZOOM);
        };
    }

    void StartOnlineSearchIfNeeded() {
        if (search_started_ || !game_ || Svc().jobs == nullptr) {
            return;
        }
        search_started_ = true;
        search_inbox_ = std::make_shared<SearchInbox>();
        const std::filesystem::path data_dir = Svc().data_dir;
        const library::Entry game = *game_;
        auto inbox = search_inbox_;
        search_job_ = Svc().jobs->Run("search manuals", [data_dir, game, inbox](Job& job) {
            auto found = library::SearchOnlineManuals(
                data_dir, game, {}, [&job] { return job.CancelRequested(); });
            std::lock_guard lock(inbox->mutex);
            inbox->results = std::move(found);
            inbox->finished = true;
            return Status{};
        });
    }

    void StartDownloadCandidate(const library::ManualCandidate& cand) {
        if (!game_ || Svc().jobs == nullptr || dl_job_) {
            return;
        }
        dl_inbox_ = std::make_shared<DownloadInbox>();
        const std::filesystem::path data_dir = Svc().data_dir;
        const library::Entry game = *game_;
        auto inbox = dl_inbox_;
        dl_job_ = Svc().jobs->Run("download manual", [data_dir, game, cand, inbox](Job& job) {
            auto res = library::DownloadManual(
                data_dir, game, cand,
                [inbox](std::uint64_t r, std::uint64_t t) {
                    std::lock_guard lock(inbox->mutex);
                    inbox->received = r;
                    inbox->total = t;
                    return true;
                },
                [&job] { return job.CancelRequested(); });
            std::lock_guard lock(inbox->mutex);
            inbox->result = std::move(res);
            inbox->finished = true;
            return Status{};
        });
    }

    void BuildBrowserUi() {
        StartOnlineSearchIfNeeded();
        ui::Node* content = BuildLevelFrame(*this, game_->name + " · Manual");
        ui::Node* list = content->Add(ui::MakeList(8));
        list->id = "manual.browser_list";
        list->pad_bottom = 28;

        std::vector<ui::RowSpec> top_rows;
        if (manual_) {
            top_rows.push_back(ActionRow(
                "manual.open_current", "Open 3D Manual Reader",
                [this] {
                    browser_mode_ = false;
                    Rebuild();
                },
                std::format("{} ({} pages · {})", manual_->title, page_count_, manual_->source)));
        }
        top_rows.push_back(ActionRow(
            "manual.import_pdf", "Import local PDF manual",
            [this] {
                PickOptions opts;
                opts.title = "Choose a game manual (.pdf)";
                opts.files = true;
                opts.extensions = {"pdf"};
                Pick(std::move(opts), [this](const std::string& path) {
                    if (!game_) return;
                    auto imported = library::ImportLocalManual(Svc().data_dir, *game_, PathFromUtf8(path));
                    if (!imported) {
                        GetStage().Toast("Could not import PDF: " + imported.error(), 4.5f);
                        return;
                    }
                    GetStage().Toast("Manual imported", 2.5f);
                    browser_mode_ = false;
                    OpenLocalManual(*imported);
                    Rebuild();
                });
            },
            "Pick any .pdf manual from your device or SD card"));
        if (manual_) {
            top_rows.push_back(ActionRow(
                "manual.remove", "Remove attached manual",
                [this] {
                    if (!game_) return;
                    (void)library::RemoveLocalManual(Svc().data_dir, game_->id);
                    ClearTextures();
                    manual_.reset();
                    page_count_ = 0;
                    GetStage().Toast("Manual removed", 2.5f);
                    Rebuild();
                },
                "Removes the cached manual from this game and the 3D Shelf"));
        }
        AddRows(list, std::move(top_rows));

        auto heading = ui::MakeHeading("Online Manuals (Internet Archive)");
        heading->pad_top = 16;
        heading->pad_bottom = 4;
        list->Add(std::move(heading));

        if (search_inbox_) {
            auto* status = list->Emplace<ui::Label>("Searching Internet Archive manual collections\xE2\x80\xA6");
            status->tone = ui::Tone::Dim;
            return;
        }
        if (candidates_.empty()) {
            auto* none = list->Emplace<ui::Label>(
                "No matching PDF manuals found online for this title. You can import a local PDF above.");
            none->tone = ui::Tone::Dim;
            std::vector<ui::RowSpec> retry;
            retry.push_back(ActionRow("manual.retry_search", "Search again", [this] {
                search_started_ = false;
                StartOnlineSearchIfNeeded();
                Rebuild();
            }));
            AddRows(list, std::move(retry));
            return;
        }

        std::vector<ui::RowSpec> online_rows;
        for (std::size_t i = 0; i < candidates_.size(); ++i) {
            const library::ManualCandidate& c = candidates_[i];
            ui::RowSpec row = ValueRow(
                std::format("manual.cand.{}", i), c.title,
                [] { return std::string("Download"); },
                [this, c] { StartDownloadCandidate(c); });
            const std::string sz = FormatBytes(c.size_bytes);
            row.description = sz.empty() ? std::format("{} · {}", c.source, c.identifier)
                                         : std::format("{} · {} · {}", c.source, sz, c.identifier);
            online_rows.push_back(std::move(row));
        }
        AddRows(list, std::move(online_rows));
    }

    std::string game_id_;
    std::optional<library::Entry> game_;
    std::optional<library::LocalManual> manual_;
    bool browser_mode_ = false;
    bool search_started_ = false;
    std::vector<library::ManualCandidate> candidates_;
    JobPtr search_job_;
    std::shared_ptr<SearchInbox> search_inbox_;
    JobPtr dl_job_;
    std::shared_ptr<DownloadInbox> dl_inbox_;

    // 3D Reader state.
    int page_count_ = 0;
    float aspect_ = 0.72f;
    int spread_ = 0;
    bool turning_ = false;
    int turn_from_spread_ = 0;
    int turn_to_spread_ = 0;
    int turn_dir_ = 1;
    float turn_t_ = 0.0f;
    float turn_vel_ = 2.6f;

    // 3D camera & gesture state.
    bool page_drag_mode_ = false; // false = Spin 3D freely; true = swipe-drag curved pages / pan when zoomed
    float yaw_ = -0.22f, target_yaw_ = -0.22f;
    float pitch_ = 0.06f, target_pitch_ = 0.06f;
    float zoom_ = 1.0f, target_zoom_ = 1.0f;
    float pan_x_ = 0.0f, pan_y_ = 0.0f;
    bool ptr_down_ = false;
    bool dragging_spin_ = false;
    bool dragging_page_ = false;
    float ptr_start_x_ = 0.0f, ptr_start_y_ = 0.0f;
    float ptr_last_x_ = 0.0f, ptr_last_y_ = 0.0f;
    std::unordered_map<std::uint64_t, std::pair<float, float>> touch_fingers_;
    float pinch_start_dist_ = 0.0f;
    float pinch_start_zoom_ = 1.0f;
    gfx::Rect stage_rect_{};

    // 3D GPU meshes & async PDF texture state.
    gfx::Mesh3D closed_mesh_;
    gfx::Mesh3D left_half_mesh_;
    gfx::Mesh3D right_half_mesh_;
    gfx::Mesh3D turning_mesh_;
    int last_built_spread_ = -1;
    std::uint64_t render_gen_ = 1;
    std::shared_ptr<RenderedInbox> page_inbox_;
    std::set<int> requested_pages_;
    std::set<int> ready_pages_;
    std::set<std::string> uploaded_keys_;

    ReaderPill* page_pill_ = nullptr;
    ReaderPill* mode_pill_ = nullptr;
};

} // namespace

DEN_REGISTER_SCREEN("manual", ManualReaderScreen);

} // namespace den::app
