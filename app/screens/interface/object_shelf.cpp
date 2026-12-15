// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "object_shelf.h"

#include <algorithm>
#include <cmath>

#include "den/app/app.h"
#include "den/app/boot.h"
#include "den/app/interfaces.h"
#include "den/app/shelf_parts.h"
#include "den/base/files.h"
#include "den/gfx/canvas.h"
#include "object_build.h"

namespace den::app {

namespace {

constexpr float PI = 3.14159265f;
constexpr float CAMERA_PITCH = 0.058f;       // ~3.3 deg elevated camera so top flaps & ridges catch softbox light
constexpr float CART_SHOWCASE_YAW = 0.21f;   // ~12 deg showcase turn for cartridge standing before its box
constexpr float DISC_SHOWCASE_YAW = 0.17f;   // ~10 deg showcase turn for sliding disc edge & diffraction gleam
constexpr float MANUAL_SHOWCASE_YAW = -0.14f; // ~-8 deg gentle angle for manual booklet tucked behind the box
constexpr float PUSH_BACK = 0.45f;           // how far side objects stand behind, in object heights
constexpr float REFLECTION_SHARE = 0.48f;    // of the object's height shows in the glass shelf reflection
constexpr float REFLECTION_BLUR = 3.8f;      // progressive blur radius (logical px) on frosted glass floor
constexpr float STICK_DEADZONE = 0.16f;
constexpr float MAX_INSPECT_PITCH = 0.56f;   // ~32 deg up/down tilt during quick inspect

float DiscSize(const GameObject& object) {
    return std::min(0.95f, object.aspect * 0.9f) * (object.mini_disc ? 0.68f : 1.0f);
}

float WrapPi(float angle) {
    while (angle > PI) {
        angle -= 2.0f * PI;
    }
    while (angle < -PI) {
        angle += 2.0f * PI;
    }
    return angle;
}

} // namespace

ObjectShelf::ObjectShelf(std::shared_ptr<const InterfaceSpec> spec) : CoverCarousel(std::move(spec)) {}

const ObjectShelf::ConsoleMeta& ObjectShelf::ConsoleFor(const std::string& system) const {
    const auto found = consoles_.find(system);
    if (found != consoles_.end()) {
        return found->second;
    }
    const auto console = Svc().plugins->FindConsole(system);
    const ConsoleLook look = spec_->LookFor(system, console ? console->group : std::string());
    ConsoleMeta meta;
    meta.object = Resolve(look.object);
    meta.color = look.color;
    meta.label = look.label.empty() ? (console ? console->short_name : system) : look.label;
    return consoles_[system] = std::move(meta);
}

const GameObject& ObjectShelf::ObjectAt(std::size_t index) const {
    const library::Entry& game = games_[index];
    const LoadedFaces* faces = faces_.Peek(game.id);
    const std::string key = game.id + (faces != nullptr ? ":f" : ":b");
    if (const auto found = own_.find(key); found != own_.end()) {
        return found->second;
    }
    GameObject base = ConsoleFor(game.system).object;
    ApplyRegionVariant(base, game, false);
    if (faces != nullptr) {
        if (std::optional<GameObject> own = OwnObject(base, *faces, &game)) {
            base = std::move(*own);
        }
    }
    return own_[key] = std::move(base);
}

const GameObject* ObjectShelf::BoxAt(std::size_t index) const {
    const library::Entry& game = games_[index];
    const GameObject& object = ObjectAt(index);
    if (!object.box) {
        return nullptr;
    }
    const LoadedFaces* faces = faces_.Peek(game.id);
    const std::string key = game.id + (faces != nullptr ? ":f" : ":b");
    if (const auto found = boxes_.find(key); found != boxes_.end()) {
        return &found->second;
    }
    GameObject box = object.Carton(faces != nullptr ? faces->cover_aspect : 0.0f);
    ApplyRegionVariant(box, game, true);
    return &(boxes_[key] = std::move(box));
}

float ObjectShelf::ObjectHeight() const {
    const bool portrait = rect.h > rect.w * 1.05f;
    if (portrait) {
        return std::max(110.0f, std::min(rect.h * 0.62f, rect.w * 0.72f));
    }
    return std::max(40.0f, std::min(rect.h * spec_->cover_height, rect.w * 0.3f));
}

float ObjectShelf::Floor() const {
    const bool portrait = rect.h > rect.w * 1.05f;
    if (portrait) {
        const float h = ObjectHeight();
        const float centered = rect.y + (rect.h - h * (1.0f + REFLECTION_SHARE * 0.50f)) * 0.5f + h;
        return std::clamp(centered, rect.y + h + 8.0f, std::max(rect.y + h + 8.0f, rect.Bottom() - 24.0f));
    }
    return rect.y + rect.h * 0.06f + spec_->bob + ObjectHeight();
}

ShelfPiece ObjectShelf::CartPiece(const Placed& p) {
    return CartPieceOf(p.height, *p.object, p.box);
}

ShelfPiece ObjectShelf::BoxPiece(const Placed& p) {
    return BoxPieceOf(p.height, *p.object);
}

ShelfPiece ObjectShelf::ManualPiece(const Placed& p, float manual_aspect) {
    const float mh = p.height * 0.90f;
    if (p.box != nullptr) {
        const ShelfPiece bp = BoxPiece(p);
        const float box_w = bp.height * p.box->aspect;
        const float box_d = bp.height * p.box->depth;
        return {
            bp.dx + box_w * 0.26f,
            bp.dz - box_d * 0.5f - mh * 0.065f,
            mh,
        };
    }
    const float obj_w = p.height * p.object->aspect;
    const float obj_d = p.height * p.object->depth;
    const float peek = std::max(obj_w * 0.28f, mh * manual_aspect * 0.24f);
    return {
        peek,
        -obj_d * 0.5f - mh * 0.065f,
        mh,
    };
}

const library::LocalManual* ObjectShelf::ManualAt(std::size_t index) const {
    if (index >= games_.size()) {
        return nullptr;
    }
    const std::uint64_t rev = library::ManualsRevision();
    if (rev != manuals_rev_) {
        manuals_.clear();
        thumb_jobs_.clear();
        manuals_rev_ = rev;
    }
    const library::Entry& game = games_[index];
    auto it = manuals_.find(game.id);
    if (it == manuals_.end()) {
        it = manuals_.emplace(game.id, library::FindLocalManual(Svc().data_dir, game)).first;
    }
    if (!it->second.has_value()) {
        return nullptr;
    }
    library::LocalManual& m = *it->second;
    if (m.cover_path.empty() && Svc().jobs != nullptr && thumb_jobs_.insert(game.id).second) {
        const std::filesystem::path data_dir = Svc().data_dir;
        const library::LocalManual copy = m;
        Svc().jobs->Run("manual cover", [data_dir, copy](Job&) {
            library::EnsureManualCoverThumbnail(data_dir, copy);
            return Status{};
        });
    } else if (m.cover_path.empty()) {
        const std::filesystem::path expected =
            Svc().data_dir / "cache" / "manuals" / (game.id + "_cover.png");
        if (IsRegularFile(expected)) {
            m.cover_path = expected;
        }
    }
    return &m;
}

const gfx::Mesh3D& ObjectShelf::ManualMesh(float aspect) const {
    const float clamped = std::clamp(aspect, 0.48f, 1.35f);
    const int key = static_cast<int>(std::lround(clamped * 100.0f));
    auto it = manual_meshes_.find(key);
    if (it != manual_meshes_.end()) {
        return *it->second;
    }
    std::vector<gfx::MeshVertex> verts;
    BuildManualBooklet(verts, clamped, 0.036f);
    auto mesh = std::make_unique<gfx::Mesh3D>();
    mesh->Set(verts);
    const gfx::Mesh3D& ref = *mesh;
    manual_meshes_.emplace(key, std::move(mesh));
    return ref;
}

gfx::Material ObjectShelf::ManualMaterialFor(ui::Context& ctx, const Placed& p,
                                             const library::LocalManual& manual) const {
    const library::Entry& game = games_[p.index];
    gfx::Material m;
    m.shell = gfx::Color{238, 234, 224, 255};
    m.light = p.light;
    m.env_tint = p.console_color;
    m.env_strength = 0.22f;
    std::string cov_path = manual.cover_path.empty() ? std::string() : PathToUtf8(manual.cover_path);
    if (cov_path.empty()) {
        cov_path = game.cover;
    }
    if (!cov_path.empty()) {
        m.cover = ctx.textures->Get(cov_path, 512);
    }
    m.label_uv = {0, 0, 1, 1};
    m.spine_uv = {0, 0, 0.05f, 1};
    return m;
}

void ObjectShelf::OnGamesSet() {
    inspect_yaw_ = 0;
    inspect_pitch_ = 0;
    inspect_hold_ = 0;
    inspect_dragging_ = false;
    inspect_index_ = index_;
}

ObjectShelf::Placed ObjectShelf::Place(std::size_t index, float time) const {
    const GameObject& object = ObjectAt(index);
    const GameObject* box = BoxAt(index);
    const ConsoleMeta& meta = ConsoleFor(games_[index].system);
    const float footprint = Footprint(object, box);
    const bool portrait = rect.h > rect.w * 1.05f;
    const float h_main =
        std::min(ObjectHeight(), rect.w * (portrait ? 0.68f : 0.26f) / std::max(0.55f, footprint));
    const float offset = static_cast<float>(index) - pos_;
    const float a = std::fabs(offset), side = offset < 0 ? -1.0f : 1.0f;
    const float weight = std::max(0.0f, 1.0f - a);
    const float near_a = std::min(a, 1.0f);
    const float scale = spec_->side_scale + (1 - spec_->side_scale) * weight;
    const float h = h_main * scale;
    const float w_main = h_main * footprint, w_side = h_main * spec_->side_scale * 0.8f;
    const float item_gap = portrait ? std::min(spec_->spacing, 18.0f) : spec_->spacing;
    const float near = w_main * 0.5f + item_gap + w_side * (portrait ? 0.48f : 0.62f);
    const float step = w_side * 0.55f + item_gap * 0.5f;
    const float distance = a <= 1 ? a * near : near + (a - 1) * step;

    Placed p{index,
             &object,
             box,
             rect.CenterX() + side * distance,
             Floor(),
             -h_main * PUSH_BACK * near_a,
             h,
             0,
             0,
             1,
             weight,
             h * footprint,
             meta.color,
             meta.label};
    const bool inspecting_this =
        index == index_ && (inspect_dragging_ || inspect_hold_ > 0.0f || std::fabs(inspect_yaw_) > 0.005f ||
                            std::fabs(inspect_pitch_) > 0.005f);
    const float sway_scale = inspecting_this ? 0.0f : weight;
    p.yaw = -side * spec_->side_angle * near_a + sway_scale * spec_->sway * std::sin(time * 0.9f);
    if (index == index_) {
        p.yaw += inspect_yaw_ * weight;
        p.pitch = inspect_pitch_ * weight;
    }
    p.light = 1.0f - spec_->side_dim * (1.0f - weight);
    // Keep the object gently elevated slightly when tilting forward/back during 360° inspect so it clears the glass.
    const float inspect_lift = index == index_ ? std::fabs(inspect_pitch_) * h * 0.14f : 0.0f;
    p.y -= spec_->bob * (0.5f + 0.5f * std::sin(time * 2.2f)) * weight + inspect_lift;
    if (index == index_ && LaunchAmount() > 0) {
        const float t = LaunchAmount();
        p.yaw *= 1 - t;
        p.pitch *= 1 - t;
        if (object.shape == "cartridge" || object.shape == "card") {
            p.y += t * h * 0.7f;
        }
        p.z += t * h_main * 0.9f;
    }
    return p;
}

gfx::Rect ObjectShelf::SelectedHitRect() const {
    if (games_.empty()) {
        return rect;
    }
    const Placed p = Place(index_, static_cast<float>(time_));
    const gfx::ProjectedPoint proj =
        gfx::Renderer3D::Project(view_w_, view_h_, p.x, p.y, p.z, CAMERA_PITCH, Floor());
    const float h = p.height * proj.scale;
    const float w = std::max(p.width, p.height * 0.6f) * proj.scale * (1.0f + 0.25f * slide_);
    return gfx::Rect{proj.x - w * 0.55f, proj.y - h * 1.04f, w * 1.15f, h * 1.08f};
}

gfx::Rect ObjectShelf::SelectedManualHitRect() const {
    if (games_.empty()) {
        return {};
    }
    const library::LocalManual* manual = ManualAt(index_);
    if (!manual) {
        return {};
    }
    const Placed p = Place(index_, static_cast<float>(time_));
    const ShelfPiece mp = ManualPiece(p, manual->aspect);
    const float cy = std::cos(p.yaw), sy = std::sin(p.yaw);
    const float wx = p.x + mp.dx * cy + mp.dz * sy;
    const float wz = p.z - mp.dx * sy + mp.dz * cy;
    const gfx::ProjectedPoint proj =
        gfx::Renderer3D::Project(view_w_, view_h_, wx, p.y, wz, CAMERA_PITCH, Floor());
    const float h = mp.height * proj.scale;
    const float w = h * std::clamp(manual->aspect, 0.48f, 1.35f);
    return gfx::Rect{proj.x - w * 0.5f, proj.y - h, w, h};
}

bool ObjectShelf::WantsDrag(float x, float y) const {
    if (games_.empty() || !rect.Contains(x, y)) {
        return false;
    }
    // Tapping the peeking manual behind the box (outside the front box hit rect) opens it!
    const gfx::Rect man_r = SelectedManualHitRect();
    if (man_r.w > 0 && man_r.Contains(x, y) && !SelectedHitRect().Contains(x, y)) {
        return true;
    }
    return !SelectedHitRect().Contains(x, y);
}

void ObjectShelf::DragTo(float x, float y) {
    // A tap on the peeking manual behind the box opens the 3D manual reader directly.
    if (ticks_ - drag_tick_ > 2 && !games_.empty() && !Launching()) {
        const gfx::Rect man_r = SelectedManualHitRect();
        if (man_r.w > 0 && man_r.Contains(x, y) && !SelectedHitRect().Contains(x, y)) {
            if (Svc().stage && Svc().stage->HasRoute("manual") &&
                Svc().library->Find(games_[index_].id)) {
                Svc().stage->Push("manual", {{"id", games_[index_].id}});
                drag_tick_ = ticks_;
                return;
            }
        }
    }
    CoverCarousel::DragTo(x, y);
}

bool ObjectShelf::WantsOrbit(float x, float y) const {
    return !games_.empty() && !Launching() && SelectedHitRect().Contains(x, y);
}

void ObjectShelf::OrbitDrag(float dx, float dy) {
    inspect_dragging_ = true;
    inspect_hold_ = 0.12f;
    const float sens = 1.0f / std::max(90.0f, ObjectHeight() * 0.45f);
    inspect_yaw_ += dx * sens * 2.4f;
    inspect_pitch_ = std::clamp(inspect_pitch_ + dy * sens * 1.4f, -MAX_INSPECT_PITCH, MAX_INSPECT_PITCH);
}

void ObjectShelf::OrbitEnd() {
    inspect_dragging_ = false;
    inspect_yaw_ = WrapPi(inspect_yaw_);
    inspect_hold_ = 0.06f;
}

gfx::Rect ObjectShelf::FocusRect() const {
    if (games_.empty()) {
        return rect;
    }
    const Placed p = Place(index_, static_cast<float>(time_));
    const gfx::ProjectedPoint proj =
        gfx::Renderer3D::Project(view_w_, view_h_, p.x, Floor(), p.z, CAMERA_PITCH, Floor());
    const float w = p.width * proj.scale * std::max(0.45f, std::fabs(std::cos(p.yaw)));
    return gfx::Rect{proj.x - w * 0.4f, proj.y + 14, w * 0.8f, 4};
}

gfx::Rect ObjectShelf::LaunchRect() const {
    if (games_.empty()) {
        return rect;
    }
    const Placed p = Place(index_, static_cast<float>(time_));
    const ShelfPiece piece = CartPiece(p);
    const gfx::ProjectedPoint proj =
        gfx::Renderer3D::Project(view_w_, view_h_, p.x + piece.dx, p.y, p.z + piece.dz, CAMERA_PITCH, Floor());
    const float h = piece.height * proj.scale, w = h * p.object->aspect;
    return gfx::Rect{proj.x - w * 0.5f, proj.y - h, w, h};
}

void ObjectShelf::OnTick(ui::Context& ctx) {
    CoverCarousel::OnTick(ctx);
    if (index_ != inspect_index_ || Launching()) {
        inspect_index_ = index_;
        inspect_dragging_ = false;
        inspect_hold_ = 0;
        inspect_yaw_ = WrapPi(inspect_yaw_);
    }

    // Right analog stick quick inspection (continuous 360° yaw spin + up/down pitch tilt).
    float rx = 0.0f, ry = 0.0f;
    if (focused && !Launching() && Svc().input != nullptr) {
        const int pads = Svc().input->PadCount();
        for (int i = 0; i < pads; ++i) {
            const input::PadState& pad = Svc().input->Pad(i);
            if (!pad.connected) {
                continue;
            }
            if (std::hypot(pad.rx, pad.ry) > std::hypot(rx, ry)) {
                rx = pad.rx;
                ry = pad.ry;
            }
        }
    }
    const float mag = std::hypot(rx, ry);
    if (mag > STICK_DEADZONE && !inspect_dragging_) {
        const float norm = (mag - STICK_DEADZONE) / (1.0f - STICK_DEADZONE);
        const float sx = (rx / mag) * norm;
        const float sy = (ry / mag) * norm;
        inspect_yaw_ += sx * 3.8f * ctx.dt;
        inspect_pitch_ = std::clamp(inspect_pitch_ + sy * 2.2f * ctx.dt, -MAX_INSPECT_PITCH, MAX_INSPECT_PITCH);
        inspect_hold_ = 0.14f;
    } else if (!inspect_dragging_) {
        if (inspect_hold_ > 0.0f) {
            inspect_hold_ = std::max(0.0f, inspect_hold_ - ctx.dt);
            if (inspect_hold_ == 0.0f) {
                inspect_yaw_ = WrapPi(inspect_yaw_);
            }
        } else {
            inspect_yaw_ = ui::Approach(inspect_yaw_, 0.0f, ctx.dt, 7.5f);
            inspect_pitch_ = ui::Approach(inspect_pitch_, 0.0f, ctx.dt, 7.5f);
        }
    }

    const bool still = std::fabs(pos_ - static_cast<float>(index_)) < 0.05f && !Launching();
    const bool disc = !games_.empty() && ConsoleFor(games_[index_].system).object.disc;
    const float target = still && disc ? 1.0f : 0.0f;
    slide_ = ui::Approach(slide_, target, ctx.dt, target > slide_ ? 4.0f : 12.0f);
}

gfx::Material ObjectShelf::MaterialFor(ui::Context& ctx, const Placed& p, bool box) const {
    const library::Entry& game = games_[p.index];
    gfx::Material m = ShelfMaterial(ctx, game, box ? *p.box : *p.object, faces_.Peek(game.id), box, p.box != nullptr,
                                    p.console_color, p.console_label);
    m.light = p.light;
    if (box && p.box != nullptr) {
        // Soft analytical cast shadow of the cartridge standing in front of this box.
        const ShelfPiece cart_p = CartPiece(p);
        const ShelfPiece box_p = BoxPiece(p);
        const float box_w = p.height * std::max(0.2f, p.box->aspect);
        const float cw = (cart_p.height * p.object->aspect) / box_w;
        const float ch = cart_p.height / std::max(1.0f, p.height);
        // Key light comes from upper-left (-0.38, +0.62, +0.68), so the shadow shifts slightly right & down.
        const float rel_u = 0.5f + (cart_p.dx - box_p.dx) / box_w + 0.045f;
        m.cast_shadow = gfx::Rect{rel_u - cw * 0.46f, 1.0f - ch * 0.94f, cw * 0.92f, ch * 0.94f};
        m.cast_shadow_strength = 0.54f * std::max(0.2f, std::cos(p.yaw));
    }
    return m;
}

void ObjectShelf::DrawContent(ui::Context& ctx) {
    if (games_.empty()) {
        return;
    }
    gfx::Renderer3D* renderer = ShelfRenderer();
    if (renderer == nullptr) {
        CoverCarousel::DrawContent(ctx);
        return;
    }
    gfx::Canvas& canvas = *ctx.canvas;
    view_w_ = canvas.Width();
    view_h_ = canvas.Height();
    const float time = static_cast<float>(time_);
    for (int d = 0; d <= 3; ++d) {
        for (const int i : {static_cast<int>(index_) - d, static_cast<int>(index_) + d}) {
            if (i >= 0 && i < static_cast<int>(games_.size()) && (d > 0 || i == static_cast<int>(index_))) {
                faces_.Get(games_[static_cast<std::size_t>(i)].id);
            }
        }
    }

    std::vector<Placed> placed;
    const float reach = 7;
    const std::size_t first = static_cast<std::size_t>(std::max(0.0f, std::floor(pos_ - reach)));
    const std::size_t last = std::min(games_.size() - 1, static_cast<std::size_t>(std::ceil(pos_ + reach)));
    for (std::size_t i = first; i <= last; ++i) {
        placed.push_back(Place(i, time));
    }
    std::sort(placed.begin(), placed.end(), [](const Placed& a, const Placed& b) { return a.z < b.z; });
    std::erase_if(placed, [&](const Placed& p) { return BootCarries(games_[p.index].id); });

    const auto model = [&](const Placed& p, const ShelfPiece& piece, float extra_yaw) {
        // Rotate around the game's vertical centre so pitch tilts cleanly around the middle of the object.
        const float pivot = p.height * 0.5f;
        return gfx::Mat4::Translate(p.x, p.y - pivot, p.z) * gfx::Mat4::Scale(1, -1, 1) *
               gfx::Mat4::RotateY(p.yaw) * gfx::Mat4::RotateX(p.pitch) *
               gfx::Mat4::Translate(piece.dx, piece.height * 0.5f - pivot, piece.dz) *
               gfx::Mat4::RotateY(extra_yaw) * gfx::Mat4::Scale(piece.height, piece.height, piece.height);
    };

    const auto draw = [&](const Placed& p, const gfx::Mat4& place, bool mirrored, bool clear) {
        const float cart_extra_yaw = p.box != nullptr ? CART_SHOWCASE_YAW : 0.0f;
        const gfx::Mat4 m = place * model(p, CartPiece(p), cart_extra_yaw);
        const gfx::Material look = MaterialFor(ctx, p, false);
        const gfx::Mesh3D* disc = p.index == index_ && slide_ > 0.01f ? p.object->DiscMesh() : nullptr;
        gfx::Mat4 at;
        gfx::Material d;
        if (disc != nullptr) {
            const float size = DiscSize(*p.object) * (p.object->umd ? 0.9f : 1.0f);
            const float start = std::max(0.0f, size * 0.5f - p.object->aspect * 0.5f);
            const float x = start + slide_ * p.object->aspect * 0.64f;
            // Negative yaw tucks the hidden left rim cleanly behind the case while angling the
            // exposed right edge slightly toward the viewer and overhead softbox light.
            const float disc_z = -(p.object->depth * 0.5f + 0.035f + 0.035f * slide_);
            at = m * gfx::Mat4::Translate(x, 0, disc_z) *
                 gfx::Mat4::RotateY(-DISC_SHOWCASE_YAW * slide_) * gfx::Mat4::Scale(size, size, size);
            d = DiscMaterial(ctx, games_[p.index], *p.object, faces_.Peek(games_[p.index].id), p.console_color);
            d.light = p.light;
        }
        if (clear) {
            if (p.box != nullptr) {
                if (const gfx::Mesh3D* box_clear = p.box->ClearMesh()) {
                    renderer->DrawClear(*box_clear, place * model(p, BoxPiece(p), 0.0f), MaterialFor(ctx, p, true),
                                        mirrored);
                }
            }
            if (const gfx::Mesh3D* lid = p.object->ClearMesh()) {
                renderer->DrawClear(*lid, m, look, mirrored);
            }
            if (disc != nullptr) {
                const gfx::Mat4 disc_at = at * gfx::Mat4::RotateZ(-time * 1.6f * slide_);
                if (const gfx::Mesh3D* hub = p.object->DiscClearMesh()) {
                    renderer->DrawClear(*hub, disc_at, d, mirrored);
                }
                if (const gfx::Mesh3D* window = p.object->UmdClearMesh()) {
                    renderer->DrawClear(*window, at, d, mirrored);
                }
            }
            return;
        }
        if (p.box != nullptr) {
            renderer->Draw(p.box->Mesh(), place * model(p, BoxPiece(p), 0.0f), MaterialFor(ctx, p, true), mirrored);
        }
        if (const library::LocalManual* manual = ManualAt(p.index)) {
            const ShelfPiece mp = ManualPiece(p, manual->aspect);
            renderer->Draw(ManualMesh(manual->aspect), place * model(p, mp, MANUAL_SHOWCASE_YAW),
                           ManualMaterialFor(ctx, p, *manual), mirrored);
        }
        if (disc != nullptr) {
            if (const gfx::Mesh3D* shell = p.object->UmdMesh()) {
                renderer->Draw(*shell, at, d, mirrored);
            }
            renderer->Draw(*disc, at * gfx::Mat4::RotateZ(-time * 1.6f * slide_), d, mirrored);
        }
        const float spin = p.object->shape == "disc" ? -time * (0.6f + 4.0f * LaunchAmount()) * p.weight : 0;
        renderer->Draw(p.object->Mesh(), spin != 0 ? m * gfx::Mat4::RotateZ(spin) : m, look, mirrored);
    };

    const float floor = Floor();
    const float refl_depth = ObjectHeight() * REFLECTION_SHARE;
    const gfx::Color active_accent = !games_.empty() ? ConsoleFor(games_[index_].system).color : spec_->accent;

    // 1. Dark glossy/frosted glass shelf surface over the blurred backdrop.
    constexpr int GLASS_BANDS = 10;
    const float band_h = refl_depth / GLASS_BANDS;
    for (int i = 0; i < GLASS_BANDS; ++i) {
        const float t = static_cast<float>(i) / GLASS_BANDS;
        const float alpha = 0.24f * (1.0f - t) * (1.0f - t);
        canvas.FillRect(gfx::Rect{0, floor + i * band_h, view_w_, band_h + 0.5f},
                        gfx::Color{8, 10, 16, 255}.WithAlpha(alpha));
    }
    // Subtle studio horizon sheen catching the active console's ambient accent on the glass plane.
    canvas.FillRect(gfx::Rect{0, floor - 2.0f, view_w_, 4.0f}, active_accent.WithAlpha(0.11f));
    canvas.FillRect(gfx::Rect{0, floor, view_w_, 1.0f}, gfx::Color{255, 255, 255, 255}.WithAlpha(0.055f));

    // 2. Smooth softly-blurred glass reflection (including clear/translucent parts!).
    if (spec_->reflection > 0) {
        const gfx::Mat4 mirror = gfx::Mat4::Translate(0, 2 * floor, 0) * gfx::Mat4::Scale(1, -1, 1);
        renderer->Begin(canvas, gfx::Rect{0, floor, view_w_, refl_depth}, CAMERA_PITCH, floor);
        for (const Placed& p : placed) {
            draw(p, mirror, true, false);
        }
        for (const Placed& p : placed) {
            draw(p, mirror, true, true);
        }
        renderer->End(canvas, std::min(0.45f, spec_->reflection * 1.25f), 0.0f, REFLECTION_BLUR);
    }

    // 3. Perspective-exact contact occlusion shadows under each physical piece on the glass.
    const auto draw_contact = [&](float wx, float wz, float piece_w, float piece_d, float yaw, float light,
                                  float lift) {
        const gfx::ProjectedPoint pt =
            gfx::Renderer3D::Project(view_w_, view_h_, wx, floor, wz, CAMERA_PITCH, floor);
        const float lift_k = std::clamp(1.0f - lift / std::max(24.0f, ObjectHeight() * 0.45f), 0.35f, 1.0f);
        const float proj_w = (piece_w * std::fabs(std::cos(yaw)) + piece_d * std::fabs(std::sin(yaw))) * pt.scale;
        const float proj_d = (piece_d * std::fabs(std::cos(yaw)) + piece_w * std::fabs(std::sin(yaw))) * pt.scale;
        for (int i = 0; i < 4; ++i) {
            const float spread = std::max(14.0f, proj_w * (0.78f + 0.14f * i));
            const float tall = std::max(4.5f, proj_d * 0.32f + 3.5f + 4.2f * i);
            const float a = (i == 0 ? 0.32f : 0.13f) * light * lift_k;
            canvas.FillRect(gfx::Rect{pt.x - spread * 0.5f, pt.y - tall * 0.5f, spread, tall},
                            gfx::Color{0, 0, 0, 255}.WithAlpha(a), tall * 0.5f);
        }
    };
    for (const Placed& p : placed) {
        const float lift = std::max(0.0f, floor - p.y);
        const float cy = std::cos(p.yaw), sy = std::sin(p.yaw);
        if (p.box != nullptr) {
            const ShelfPiece bp = BoxPiece(p);
            const float bx = p.x + bp.dx * cy + bp.dz * sy;
            const float bz = p.z - bp.dx * sy + bp.dz * cy;
            draw_contact(bx, bz, bp.height * p.box->aspect, bp.height * p.box->depth, p.yaw, p.light, lift);
            const ShelfPiece cp = CartPiece(p);
            const float cx = p.x + cp.dx * cy + cp.dz * sy;
            const float cz = p.z - cp.dx * sy + cp.dz * cy;
            draw_contact(cx, cz, cp.height * p.object->aspect, cp.height * p.object->depth,
                         p.yaw + CART_SHOWCASE_YAW, p.light, lift);
        } else {
            draw_contact(p.x, p.z, p.height * p.object->aspect, p.height * p.object->depth, p.yaw, p.light, lift);
        }
        if (const library::LocalManual* manual = ManualAt(p.index)) {
            const ShelfPiece mp = ManualPiece(p, manual->aspect);
            const float mx = p.x + mp.dx * cy + mp.dz * sy;
            const float mz = p.z - mp.dx * sy + mp.dz * cy;
            draw_contact(mx, mz, mp.height * manual->aspect, mp.height * 0.038f, p.yaw + MANUAL_SHOWCASE_YAW,
                         p.light, lift);
        }
    }

    // 4. Main 3D studio scene: opaque pass then two-pass clear/translucent pass.
    // Leave generous room below `floor` so turned boxes and pitched inspections never clip at the front edge.
    const gfx::Mat4 none;
    const float front_margin = std::max(28.0f, ObjectHeight() * 0.16f);
    renderer->Begin(canvas, gfx::Rect{0, rect.y, view_w_, floor - rect.y + front_margin}, CAMERA_PITCH, floor);
    for (const Placed& p : placed) {
        draw(p, none, false, false);
    }
    for (const Placed& p : placed) {
        draw(p, none, false, true);
    }
    renderer->End(canvas);
}

} // namespace den::app
