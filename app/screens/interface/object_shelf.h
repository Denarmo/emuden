// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The "shelf3d" layout's row: each game as a studio-lit PBR 3D object (cartridge, card,
// case, jewel case, disc) resting on a dark glossy glass shelf with softly blurred
// reflections, perspective-accurate contact & cast shadows, regional shell variants,
// procedural spine fallbacks, and spring-back 360° quick inspection via right stick or drag.

#pragma once

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include "cover_carousel.h"
#include "den/app/game_faces.h"
#include "den/app/game_objects.h"
#include "den/app/shelf_parts.h"
#include "den/library/manuals.h"

namespace den::app {

class ObjectShelf final : public CoverCarousel {
public:
    explicit ObjectShelf(std::shared_ptr<const InterfaceSpec> spec);

    gfx::Rect FocusRect() const override;
    gfx::Rect LaunchRect() const override;
    bool WantsDrag(float x, float y) const override;
    bool WantsOrbit(float x, float y) const override;
    void DragTo(float x, float y) override;
    void OrbitDrag(float dx, float dy) override;
    void OrbitEnd() override;

protected:
    void DrawContent(ui::Context& ctx) override;
    void OnTick(ui::Context& ctx) override;
    void OnGamesSet() override;

private:
    struct ConsoleMeta {
        GameObject object;
        gfx::Color color{120, 150, 210, 255};
        std::string label;
    };
    // One game in its place: the anchor is the middle of its bottom on the floor.
    struct Placed {
        std::size_t index;
        const GameObject* object; // the cartridge, card, case or disc
        const GameObject* box;    // its box/case behind it, or null
        float x, y, z;
        float height, yaw, pitch, light, weight;
        float width; // across, at the front
        gfx::Color console_color{120, 150, 210, 255};
        std::string console_label;
    };
    const ConsoleMeta& ConsoleFor(const std::string& system) const;
    const GameObject& ObjectAt(std::size_t index) const;
    const GameObject* BoxAt(std::size_t index) const;
    const library::LocalManual* ManualAt(std::size_t index) const;
    const gfx::Mesh3D& ManualMesh(float aspect) const;
    Placed Place(std::size_t index, float time) const;
    gfx::Rect SelectedHitRect() const;
    gfx::Rect SelectedManualHitRect() const;
    static ShelfPiece CartPiece(const Placed& p);
    static ShelfPiece BoxPiece(const Placed& p);
    static ShelfPiece ManualPiece(const Placed& p, float manual_aspect);
    float Floor() const;
    float ObjectHeight() const;
    gfx::Material MaterialFor(ui::Context& ctx, const Placed& p, bool box) const;
    gfx::Material ManualMaterialFor(ui::Context& ctx, const Placed& p, const library::LocalManual& manual) const;

    mutable std::map<std::string, ConsoleMeta> consoles_; // by system
    mutable std::map<std::string, GameObject> own_;       // by game: regional + custom shell
    mutable std::map<std::string, GameObject> boxes_;     // by game: regional + cover aspect
    mutable std::map<std::string, std::optional<library::LocalManual>> manuals_;
    mutable std::set<std::string> thumb_jobs_;
    mutable std::uint64_t manuals_rev_ = 0;
    mutable std::map<int, std::unique_ptr<gfx::Mesh3D>> manual_meshes_;
    mutable FaceLoader faces_;
    float slide_ = 0; // the selected case's disc: 0 inside, 1 out
    float view_h_ = 720, view_w_ = 1280;
    // Interactive spring-back 360° quick inspection (right stick or direct drag on selected).
    std::size_t inspect_index_ = 0;
    float inspect_yaw_ = 0, inspect_pitch_ = 0;
    float inspect_hold_ = 0;
    bool inspect_dragging_ = false;
};

} // namespace den::app
