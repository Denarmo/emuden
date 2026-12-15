// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// Ties the engine host to the app: the window stays visible with EmuDEN's loading view while
// an ECP engine precompiles and hides once the game presents, its play time is booked in the
// library, and a page covers the app for non-controlled engine launches.

#include <algorithm>

#include "den/app/app.h"
#include "den/app/boot.h"
#include "den/app/engine_loading_view.h"
#include "den/app/frame.h"
#include "den/app/registry.h"

namespace den::app {

namespace {

constexpr const char* RUNNING_ROUTE = "engine.running";

class EngineRunningScreen final : public ui::Page {
public:
    void Build() override {
        const engine::LaunchRequest* request = Svc().engine->Current();
        cancelling_ = false;
        EngineLoadingInfo info;
        if (request) {
            info.title = request->title;
            if (Svc().plugins) {
                if (const auto console = Svc().plugins->FindConsole(request->system)) {
                    info.console_name = console->name;
                }
            }
            if (Svc().library) {
                if (const auto game = Svc().library->Find(request->game_id)) {
                    info.cover_path = game->cover;
                }
            }
        }
        loading_.Reset(std::move(info));

        ui::Node* content = BuildPlainFrame(*this, request ? request->title : "Playing");
        content->Add(std::make_unique<ui::Label>("The game is running in its own window."));
        auto stop = std::make_unique<ui::Button>("Stop the game", [] { Svc().engine->Stop(); });
        stop->id = "engine.stop";
        SetFocus(content->Add(std::move(stop)));
    }
    bool Immersive() const override {
        return IsLoading();
    }
    void Update(ui::Context& ctx) override {
        if (const engine::Control* control = LoadingControl()) {
            loading_.Update(control->GetLoading(), cancelling_, ctx.dt);
        }
    }
    void Draw(ui::Context& ctx, const gfx::Rect& area) override {
        if (IsLoading()) {
            const Services::SafePadding safe = SafeMargins();
            const gfx::Rect safe_room{
                area.x + safe.left,
                area.y + safe.top,
                std::max(100.0f, area.w - safe.left - safe.right),
                std::max(100.0f, area.h - safe.top - safe.bottom),
            };
            loading_.Draw(ctx, area, safe_room);
            return;
        }
        ui::Page::Draw(ctx, area);
    }
    bool OnEvent(const input::Event& event) override {
        if (IsLoading()) {
            if (!BootShowing() &&
                loading_.HandleEvent(event, Svc().canvas->Scale()) == LoadingAction::CancelRequested) {
                cancelling_ = true;
                Svc().engine->Stop();
            }
            return true;
        }
        return event.type == input::Event::Type::Nav && event.family != input::PadFamily::Keyboard;
    }
    bool OnNav(input::Nav nav) override {
        return nav == input::Nav::Back;
    }
    std::vector<ui::Hint> Hints() const override {
        return {};
    }

private:
    const engine::Control* LoadingControl() const {
        if (!Svc().engine || !Svc().engine->Running()) {
            return nullptr;
        }
        const engine::Control* control = Svc().engine->Control();
        return (control != nullptr && !control->Playing()) ? control : nullptr;
    }
    bool IsLoading() const {
        return LoadingControl() != nullptr;
    }

    EngineLoadingView loading_;
    bool cancelling_ = false;
};

void Startup() {
    engine::Hooks hooks;
    hooks.window = Svc().window;
    hooks.record_play = [](const std::string& id, std::int64_t started, std::int64_t seconds) {
        if (Svc().library) {
            Svc().library->RecordPlay(id, started, seconds);
        }
    };
    Svc().engine->Attach(std::move(hooks));
}

void Frame() {
    Services& svc = Svc();
    if (!svc.engine || !svc.stage) {
        return;
    }
    svc.engine->Pump();
    const ui::Page* top = svc.stage->Top();
    const bool covered = top && top->Route() == RUNNING_ROUTE;
    // A session the player screen drives is shown there.
    const engine::LaunchRequest* current = svc.engine->Current();
    const bool own = svc.engine->Running() && !(current && current->controlled);
    if (own && !covered) {
        svc.stage->Push(RUNNING_ROUTE);
    } else if (!own && covered) {
        svc.stage->Pop();
    }
}

} // namespace

DEN_REGISTER_SCREEN(RUNNING_ROUTE, EngineRunningScreen);
DEN_REGISTER_STARTUP(Startup);
DEN_REGISTER_FRAME(Frame);

} // namespace den::app
