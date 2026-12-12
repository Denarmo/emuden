// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Shelf's object of one game outside its row: its cartridge angled before its box, its case
// or its disc, lit in the studio PBR shader, as the "shelf3d" layout draws the selected game.

#include <algorithm>

#include "den/app/app.h"
#include "den/app/interfaces.h"
#include "den/app/shelf_parts.h"
#include "den/gfx/canvas.h"

namespace den::app {

namespace {

constexpr float TURN = -0.36f;
constexpr float CAMERA_PITCH = 0.055f;
constexpr float CART_SHOWCASE_YAW = 0.21f;

class ShelfPreview final : public ui::Node {
public:
    ShelfPreview(const InterfaceSpec& spec, library::Entry game, float w, float h) : game_(std::move(game)) {
        width = w;
        height = h;
        const auto console = Svc().plugins->FindConsole(game_.system);
        const ConsoleLook cl = spec.LookFor(game_.system, console ? console->group : std::string());
        console_color_ = cl.color;
        console_label_ = cl.label.empty() ? (console ? console->short_name : game_.system) : cl.label;
        look_ = Resolve(cl.object);
        ApplyRegionVariant(look_, game_, false);
        object_ = look_;
        if (look_.box) {
            GameObject bx = look_.Carton(0);
            ApplyRegionVariant(bx, game_, true);
            box_ = std::move(bx);
        }
    }

protected:
    void DrawContent(ui::Context& ctx) override {
        gfx::Renderer3D* renderer = ShelfRenderer();
        if (renderer == nullptr) {
            return;
        }
        const LoadedFaces* faces = faces_.Get(game_.id);
        if (faces != nullptr && !shaped_) {
            shaped_ = true;
            if (std::optional<GameObject> own = OwnObject(look_, *faces, &game_)) {
                object_ = std::move(*own);
            }
            if (look_.box) {
                GameObject bx = look_.Carton(faces->cover_aspect);
                ApplyRegionVariant(bx, game_, true);
                box_ = std::move(bx);
            }
        }
        const GameObject* box = box_ ? &*box_ : nullptr;
        const float footprint = Footprint(object_, box);
        const float h = std::min(rect.h * 0.84f, rect.w * 0.92f / std::max(0.1f, footprint));
        const float x = rect.CenterX(), floor = rect.Bottom() - rect.h * 0.06f;

        gfx::Canvas& canvas = *ctx.canvas;
        for (int i = 0; i < 4; ++i) {
            const float spread = h * footprint * (0.76f + 0.12f * i), tall = 5.0f + 4.5f * i;
            canvas.FillRect(gfx::Rect{x - spread * 0.5f, floor - tall * 0.5f, spread, tall},
                            gfx::Color{0, 0, 0, 255}.WithAlpha(0.10f), tall * 0.5f);
        }
        const auto model = [&](const ShelfPiece& piece, float extra_yaw) {
            return gfx::Renderer3D::Model(x, floor, 0, TURN) *
                   gfx::Mat4::Translate(piece.dx, piece.height * 0.5f, piece.dz) * gfx::Mat4::RotateY(extra_yaw) *
                   gfx::Mat4::Scale(piece.height, piece.height, piece.height);
        };
        const ShelfPiece cart_p = CartPieceOf(h, object_, box);
        const gfx::Mat4 cart = model(cart_p, box != nullptr ? CART_SHOWCASE_YAW : 0.0f);
        const gfx::Material look =
            ShelfMaterial(ctx, game_, object_, faces, false, box != nullptr, console_color_, console_label_);
        const gfx::Mat4 box_model = box != nullptr ? model(BoxPieceOf(h, object_), 0.0f) : gfx::Mat4{};
        gfx::Material box_look =
            box != nullptr ? ShelfMaterial(ctx, game_, *box, faces, true, true, console_color_, console_label_)
                           : gfx::Material{};
        if (box != nullptr) {
            // Soft analytical shadow of the angled cartridge onto the box front behind it.
            const float cw = (CART_SHARE * object_.aspect) / std::max(0.2f, box->aspect);
            const float ch = CART_SHARE;
            const float cx_u = std::clamp(0.5f + (cart_p.dx - BoxPieceOf(h, object_).dx) / (h * box->aspect) + 0.03f,
                                          0.0f, 1.0f);
            box_look.cast_shadow = gfx::Rect{cx_u - cw * 0.48f, 1.0f - ch * 0.96f, cw * 0.96f, ch * 0.96f};
            box_look.cast_shadow_strength = 0.52f;
        }
        renderer->Begin(canvas, gfx::Rect{rect.x - rect.w * 0.1f, rect.y, rect.w * 1.2f, rect.h}, CAMERA_PITCH, floor);
        if (box != nullptr) {
            renderer->Draw(box->Mesh(), box_model, box_look);
        }
        renderer->Draw(object_.Mesh(), cart, look);
        if (box != nullptr) {
            if (const gfx::Mesh3D* box_clear = box->ClearMesh()) {
                renderer->DrawClear(*box_clear, box_model, box_look);
            }
        }
        if (const gfx::Mesh3D* lid = object_.ClearMesh()) {
            renderer->DrawClear(*lid, cart, look);
        }
        renderer->End(canvas);
    }

private:
    library::Entry game_;
    gfx::Color console_color_{120, 150, 210, 255};
    std::string console_label_;
    GameObject look_, object_;
    std::optional<GameObject> box_;
    bool shaped_ = false;
    FaceLoader faces_;
};

} // namespace

std::unique_ptr<ui::Node> MakeShelfPreview(const library::Entry& game, float width, float height) {
    const std::shared_ptr<const InterfaceSpec> spec = ChosenInterface();
    if (spec == nullptr || spec->layout != "shelf3d" || ShelfRenderer() == nullptr) {
        return nullptr;
    }
    return std::make_unique<ShelfPreview>(*spec, game, width, height);
}

} // namespace den::app
