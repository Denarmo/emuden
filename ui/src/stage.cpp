// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>

#include "den/base/json.h"
#include "den/base/log.h"
#include "den/ui/glyphs.h"
#include "den/ui/page.h"
#include "den/ui/selection.h"
#include "den/ui/text_entry.h"
#include "den/ui/widgets.h"
#include "den/ui/translate.h"

namespace den::ui {

namespace {

using input::Nav;
constexpr float HINT_BAR_HEIGHT = 48;

} // namespace

struct Stage::Impl {
    struct Pending {
        enum class Op { Push, Replace, Pop, PopToRoot } op;
        std::string route;
        Params params;
    };
    struct ToastItem {
        std::string text;
        float left = 0;
    };
    struct Dialog {
        std::string title, message;
        std::vector<Choice> choices;
        std::vector<gfx::Rect> rects;
        int selected = 0;
    };

    std::map<std::string, Factory> routes;
    std::vector<std::unique_ptr<Page>> stack;
    std::vector<Pending> pending;
    std::vector<ToastItem> toasts;
    std::string note;
    float note_fraction = -1;
    std::unique_ptr<Dialog> dialog;
    std::unique_ptr<TextEntry> entry;
    KeyboardSetup keyboard;
    bool by_pad = false; // the last input was a pad's button, not a touch or a key
    float scale = 1.0f;

    void CloseEntry(TextEntry::Outcome outcome) {
        if (outcome == TextEntry::Outcome::Open) {
            return;
        }
        // Closed first: the callback may ask for the next text.
        const std::unique_ptr<TextEntry> closed = std::move(entry);
        if (outcome == TextEntry::Outcome::Done) {
            closed->Finish();
        }
    }

    void Show(Page* page) {
        if (page) {
            page->Prepare();
            page->OnShow();
        }
    }

    std::unique_ptr<Page> Make(Stage& stage, const std::string& route, Params params) {
        const auto it = routes.find(route);
        if (it == routes.end()) {
            log::Error("ui", "no screen is registered for the route '{}'", route);
            return nullptr;
        }
        std::unique_ptr<Page> page = it->second();
        page->stage_ = &stage;
        page->route_ = route;
        page->params_ = std::move(params);
        return page;
    }

    void Apply(Stage& stage) {
        // Operations queued while applying (a page pushing from OnShow) run in the same pass.
        for (std::size_t i = 0; i < pending.size(); ++i) {
            Pending op = std::move(pending[i]);
            switch (op.op) {
            case Pending::Op::Push:
            case Pending::Op::Replace: {
                std::unique_ptr<Page> page = Make(stage, op.route, std::move(op.params));
                if (!page) {
                    break;
                }
                if (!stack.empty()) {
                    stack.back()->OnHide();
                    if (op.op == Pending::Op::Replace) {
                        stack.pop_back();
                    }
                }
                stack.push_back(std::move(page));
                Show(stack.back().get());
                break;
            }
            case Pending::Op::Pop:
                if (stack.size() > 1) {
                    stack.back()->OnHide();
                    stack.pop_back();
                    Show(stack.back().get());
                } else if (stage.on_back_at_root) {
                    stage.on_back_at_root();
                }
                break;
            case Pending::Op::PopToRoot:
                if (stack.size() > 1) {
                    stack.back()->OnHide();
                    stack.resize(1);
                    Show(stack.back().get());
                }
                break;
            }
        }
        pending.clear();
    }

    void DrawHints(Context& ctx, Page& page) {
        const Theme& theme = *ctx.theme;
        gfx::Canvas& canvas = *ctx.canvas;
        const float y = canvas.Height() - HINT_BAR_HEIGHT;
        float x = canvas.Width() - theme.margin;
        std::vector<Hint> hints = page.Hints();
        const float glyph_h = 26;
        // Right of the side panels (the rail); on a narrow page the hints between the first
        // and the last go first, then the spacing shrinks.
        float left = theme.margin;
        for (const auto& child : page.Root().Children()) {
            if (child->chrome && child->visible) {
                left = std::max(left, child->rect.Right() + theme.margin);
            }
        }
        float spacing = 24;
        const auto total = [&] {
            float sum = spacing * static_cast<float>(hints.size() > 0 ? hints.size() - 1 : 0);
            for (const Hint& hint : hints) {
                sum += HintWidth(ctx, ctx.family, hint.nav, Translate(hint.text), glyph_h);
            }
            return sum;
        };
        while (hints.size() > 2 && total() > x - left) {
            hints.erase(hints.end() - 2);
        }
        if (total() > x - left) {
            spacing = 12;
        }
        for (auto it = hints.rbegin(); it != hints.rend(); ++it) {
            x -= HintWidth(ctx, ctx.family, it->nav, Translate(it->text), glyph_h);
            DrawHint(ctx, ctx.family, it->nav, Translate(it->text), x, y + 11, glyph_h, theme.fg);
            x -= spacing;
        }
    }

    void DrawToasts(Context& ctx) {
        const Theme& theme = *ctx.theme;
        float y = 24;
        for (ToastItem& toast : toasts) {
            toast.left -= ctx.dt;
            const float w = std::min(ctx.canvas->Width() - 64, ctx.Text().Measure(toast.text, theme.text_body) + 40);
            const gfx::Rect box{(ctx.canvas->Width() - w) * 0.5f, y, w, 44};
            ctx.canvas->FillRect(box, theme.dialog, 22);
            ctx.canvas->StrokeRect(box, theme.panel_strong, 1.5f, 22);
            ctx.canvas->DrawText(ctx.Text().Elide(toast.text, theme.text_body, w - 40), box.x + 20, box.y + 10,
                                 theme.text_body, theme.fg);
            y += 52;
        }
        std::erase_if(toasts, [](const ToastItem& t) { return t.left <= 0; });
        if (!note.empty()) {
            const float w = std::min(ctx.canvas->Width() - 64, ctx.Text().Measure(note, theme.text_body) + 40);
            const gfx::Rect box{(ctx.canvas->Width() - w) * 0.5f, y, w, 44};
            ctx.canvas->FillRect(box, theme.dialog, 22);
            ctx.canvas->StrokeRect(box, theme.panel_strong, 1.5f, 22);
            ctx.canvas->DrawText(ctx.Text().Elide(note, theme.text_body, w - 40), box.x + 20, box.y + 8,
                                 theme.text_body, theme.fg);
            if (note_fraction >= 0) {
                const gfx::Rect track{box.x + 20, box.Bottom() - 9, box.w - 40, 3};
                ctx.canvas->FillRect(track, theme.panel_strong, 1.5f);
                ctx.canvas->FillRect(gfx::Rect{track.x, track.y, track.w * std::min(note_fraction, 1.0f), track.h},
                                     theme.fg, 1.5f);
            }
        }
    }

    void DrawDialog(Context& ctx) {
        const Theme& theme = *ctx.theme;
        gfx::Canvas& canvas = *ctx.canvas;
        canvas.FillRect(gfx::Rect{0, 0, canvas.Width(), canvas.Height()}, theme.scrim);
        const float w = std::min(560.0f, canvas.Width() - 48);
        const std::vector<std::string> lines = WrapText(ctx.Text(), dialog->message, theme.text_body, w - 56);
        const std::size_t count = dialog->choices.size();
        const bool stacked = count > 2;
        const float buttons_h =
            count == 0 ? 0.0f : stacked ? static_cast<float>(count) * 48.0f + static_cast<float>(count - 1) * 10.0f
                                        : 48.0f;
        const float h = 64 + 28 * static_cast<float>(lines.size()) + 24 + buttons_h + 24;
        const gfx::Rect box{(canvas.Width() - w) * 0.5f, (canvas.Height() - h) * 0.5f, w, h};
        canvas.FillRect(box, theme.dialog, theme.radius + 6);
        canvas.DrawText(dialog->title, box.x + 28, box.y + 22, theme.text_heading, theme.fg, gfx::FONT_BOLD);
        float y = box.y + 64;
        for (const std::string& line : lines) {
            canvas.DrawText(line, box.x + 28, y, theme.text_body, theme.text_dim);
            y += 28;
        }
        dialog->rects.resize(count);
        const float by = box.Bottom() - 24 - buttons_h;
        if (stacked) {
            for (std::size_t i = 0; i < count; ++i) {
                dialog->rects[i] = gfx::Rect{box.x + 28, by + static_cast<float>(i) * 58.0f, w - 56, 48};
            }
        } else if (count == 2) {
            const float button_w = (w - 56 - 16) * 0.5f;
            dialog->rects[0] = gfx::Rect{box.x + 28, by, button_w, 48};
            dialog->rects[1] = gfx::Rect{dialog->rects[0].Right() + 16, by, button_w, 48};
        } else if (count == 1) {
            dialog->rects[0] = gfx::Rect{box.x + 28, by, w - 56, 48};
        }
        for (std::size_t i = 0; i < count; ++i) {
            const gfx::Rect& r = dialog->rects[i];
            const bool selected = dialog->selected == static_cast<int>(i);
            const std::string shown = ctx.Text().Elide(dialog->choices[i].label, theme.text_body, r.w - 24, gfx::FONT_BOLD);
            canvas.FillRect(r, selected ? theme.panel_strong : theme.panel, theme.radius);
            const float tw = ctx.Text().Measure(shown, theme.text_body, gfx::FONT_BOLD);
            canvas.DrawText(shown, r.x + (r.w - tw) * 0.5f, r.y + 12, theme.text_body, theme.fg, gfx::FONT_BOLD);
            if (selected) {
                DrawSelectionBorder(canvas, r, theme.radius, ctx.time, theme.accent);
            }
        }
    }

    // Backing out (`index < 0`) runs no choice action.
    void PickChoice(int index) {
        std::function<void()> action;
        if (dialog && index >= 0 && static_cast<std::size_t>(index) < dialog->choices.size()) {
            action = std::move(dialog->choices[static_cast<std::size_t>(index)].action);
        }
        dialog.reset();
        if (action) {
            action();
        }
    }

    void DialogEvent(const input::Event& event) {
        using Type = input::Event::Type;
        const int count = static_cast<int>(dialog->choices.size());
        if (event.type == Type::Nav) {
            if (count > 0 && (event.nav == Nav::Left || event.nav == Nav::Up)) {
                dialog->selected = (dialog->selected + count - 1) % count;
            } else if (count > 0 && (event.nav == Nav::Right || event.nav == Nav::Down)) {
                dialog->selected = (dialog->selected + 1) % count;
            } else if (event.nav == Nav::Confirm && !event.repeat) {
                PickChoice(dialog->selected);
            } else if (event.nav == Nav::Back) {
                PickChoice(-1);
            }
        } else if (event.type == Type::PointerUp) {
            const float x = event.x / scale, y = event.y / scale;
            for (int i = 0; i < count && static_cast<std::size_t>(i) < dialog->rects.size(); ++i) {
                if (dialog->rects[static_cast<std::size_t>(i)].Contains(x, y)) {
                    PickChoice(i);
                    return;
                }
            }
        }
    }
};

Stage::Stage() : impl_(std::make_unique<Impl>()) {}
Stage::~Stage() = default;

void Stage::Register(const std::string& route, Factory factory) {
    impl_->routes[route] = std::move(factory);
}

bool Stage::HasRoute(const std::string& route) const {
    return impl_->routes.count(route) != 0;
}

void Stage::Push(const std::string& route, Params params) {
    impl_->pending.push_back({Impl::Pending::Op::Push, route, std::move(params)});
}

void Stage::Replace(const std::string& route, Params params) {
    impl_->pending.push_back({Impl::Pending::Op::Replace, route, std::move(params)});
}

void Stage::Pop() {
    impl_->pending.push_back({Impl::Pending::Op::Pop, {}, {}});
}

void Stage::PopToRoot() {
    impl_->pending.push_back({Impl::Pending::Op::PopToRoot, {}, {}});
}

Page* Stage::Top() const {
    return impl_->stack.empty() ? nullptr : impl_->stack.back().get();
}

std::size_t Stage::Depth() const {
    return impl_->stack.size();
}

void Stage::Toast(std::string text, float seconds) {
    log::Info("ui", "toast: {}", text);
    impl_->toasts.push_back({Translate(text), seconds});
    if (impl_->toasts.size() > 4) {
        impl_->toasts.erase(impl_->toasts.begin());
    }
}

void Stage::SetNote(std::string text, float fraction) {
    if (text != impl_->note && !text.empty() && impl_->note.empty()) {
        log::Info("ui", "note: {}", text);
    }
    impl_->note = Translate(text);
    impl_->note_fraction = fraction;
}

void Stage::Choose(std::string title, std::string message, std::vector<Choice> choices, int initial) {
    impl_->dialog = std::make_unique<Impl::Dialog>();
    impl_->dialog->title = Translate(title);
    impl_->dialog->message = Translate(message);
    for (Choice& choice : choices) {
        choice.label = Translate(choice.label);
    }
    impl_->dialog->choices = std::move(choices);
    const int count = static_cast<int>(impl_->dialog->choices.size());
    impl_->dialog->selected = count > 0 ? std::clamp(initial, 0, count - 1) : 0;
}

void Stage::Confirm(std::string title, std::string message, std::string yes_label,
                    std::function<void()> on_yes, std::string no_label, bool yes_first,
                    std::function<void()> on_no) {
    std::vector<Choice> choices;
    choices.push_back({std::move(no_label), std::move(on_no)});
    choices.push_back({std::move(yes_label), std::move(on_yes)});
    Choose(std::move(title), std::move(message), std::move(choices), yes_first ? 1 : 0);
}

bool Stage::DialogOpen() const {
    return impl_->dialog != nullptr || impl_->entry != nullptr;
}

void Stage::AskText(TextRequest request, std::function<void(const std::string&)> on_done) {
    impl_->entry.reset(); // one keyboard session at a time
    impl_->entry =
        std::make_unique<TextEntry>(std::move(request), std::move(on_done), impl_->keyboard, impl_->by_pad);
}

TextEntry* Stage::Entry() const {
    return impl_->entry.get();
}

void Stage::SetKeyboard(const KeyboardSetup& setup) {
    impl_->keyboard = setup;
}

bool Stage::TextEntryOpen() const {
    return impl_->entry != nullptr;
}

void Stage::HandleEvent(const input::Event& event) {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point origin = Clock::now();
    HandleEvent(event, std::chrono::duration<double>(Clock::now() - origin).count());
}

void Stage::HandleEvent(const input::Event& event, double time) {
    impl_->Apply(*this);
    using Type = input::Event::Type;
    if (event.type == Type::Nav) {
        impl_->by_pad = event.family != input::PadFamily::Keyboard;
    } else if (event.type == Type::PointerDown || event.type == Type::Key) {
        impl_->by_pad = false;
    }
    if (impl_->dialog) {
        impl_->DialogEvent(event);
    } else if (impl_->entry) {
        impl_->CloseEntry(impl_->entry->HandleEvent(event, impl_->scale));
    } else if (Page* page = Top()) {
        page->Dispatch(event, impl_->scale, time);
    }
    impl_->Apply(*this);
}

void Stage::Frame(Context& ctx) {
    impl_->Apply(*this);
    impl_->scale = ctx.canvas->Scale();
    gfx::Canvas& canvas = *ctx.canvas;
    if (impl_->entry) {
        // What the platform's keyboard did since the last frame.
        impl_->CloseEntry(impl_->entry->Update(ctx.dt));
        impl_->Apply(*this);
    }
    if (Page* page = Top()) {
        page->Prepare();
        page->Update(ctx);
        impl_->Apply(*this);
        page = Top();
        page->Prepare();
        // Without buttons to name (a touch-only device, or a portrait phone navigated by touch)
        // hide the gamepad hint bar so bottom rails and touch layouts run cleanly to the edge.
        const bool touch_portrait = !impl_->by_pad && canvas.Height() > canvas.Width();
        const bool immersive = page->Immersive() || !ctx.show_hints || touch_portrait;
        const gfx::Rect area{0, 0, canvas.Width(), canvas.Height() - (immersive ? 0 : HINT_BAR_HEIGHT)};
        page->Draw(ctx, area);
        if (!immersive) {
            // Side panels (the rail) run down beside the hint bar; bottom rails do not.
            for (const auto& child : page->Root().Children()) {
                if (child->chrome && child->background.a > 0 &&
                    child->rect.w < area.w * 0.6f && child->rect.h >= area.h * 0.5f) {
                    canvas.FillRect({child->rect.x, area.h, child->rect.w, HINT_BAR_HEIGHT}, child->background);
                }
            }
            impl_->DrawHints(ctx, *page);
        }
    }
    if (impl_->entry) {
        impl_->entry->Draw(ctx);
    }
    impl_->DrawToasts(ctx);
    if (impl_->dialog) {
        impl_->DrawDialog(ctx);
    }
}

std::string Stage::StateJson() const {
    std::vector<std::pair<std::string, JsonValue>> members;
    const Page* page = Top();
    members.emplace_back("route", JsonString(page ? page->Route() : ""));
    members.emplace_back("depth", JsonNumber(static_cast<double>(Depth())));
    if (page && page->Focus()) {
        members.emplace_back("focus", JsonObject({{"id", JsonString(page->Focus()->id)},
                                                  {"label", JsonString(page->Focus()->label)}}));
    } else {
        members.emplace_back("focus", JsonValue{});
    }
    if (impl_->dialog) {
        std::string selected_label;
        if (impl_->dialog->selected >= 0 &&
            static_cast<std::size_t>(impl_->dialog->selected) < impl_->dialog->choices.size()) {
            selected_label = impl_->dialog->choices[static_cast<std::size_t>(impl_->dialog->selected)].label;
        }
        members.emplace_back("dialog", JsonObject({{"title", JsonString(impl_->dialog->title)},
                                                   {"selected", JsonString(selected_label)}}));
    }
    if (impl_->entry) {
        members.emplace_back("text_entry", JsonObject({{"title", JsonString(impl_->entry->Title())},
                                                       {"text", JsonString(impl_->entry->Text())},
                                                       {"mode", JsonString(impl_->entry->Mode())},
                                                       {"key", JsonString(impl_->entry->SelectedKey())}}));
    }
    std::vector<JsonValue> toasts;
    for (const auto& toast : impl_->toasts) {
        toasts.push_back(JsonString(toast.text));
    }
    members.emplace_back("toasts", JsonArray(std::move(toasts)));
    if (!impl_->note.empty()) {
        members.emplace_back("note", JsonString(impl_->note));
    }
    // Every scrolling node of the page: where it is, how far it can go, whether it moves.
    std::vector<JsonValue> scrollers;
    const auto collect = [&](const auto& self, const Node& node) -> void {
        if (!node.visible) {
            return;
        }
        if (node.scrollable) {
            scrollers.push_back(JsonObject({{"id", JsonString(node.id)},
                                            {"axis", JsonString(node.axis == Axis::Row ? "row" : "column")},
                                            {"y", JsonNumber(static_cast<double>(node.rect.y))},
                                            {"pos", JsonNumber(static_cast<double>(node.scroller.Position()))},
                                            {"max", JsonNumber(static_cast<double>(node.scroller.Max()))},
                                            {"speed", JsonNumber(static_cast<double>(node.scroller.Velocity()))},
                                            {"moving", JsonBool(node.scroller.Moving())}}));
        }
        for (const auto& child : node.Children()) {
            self(self, *child);
        }
    };
    if (page) {
        collect(collect, const_cast<Page*>(page)->Root());
    }
    members.emplace_back("scroll", JsonArray(std::move(scrollers)));
    return WriteJson(JsonObject(std::move(members)));
}

namespace {
AnnounceCallback& GlobalAnnounce() {
    static AnnounceCallback cb;
    return cb;
}
} // namespace

void SetAnnounceCallback(AnnounceCallback cb) {
    GlobalAnnounce() = std::move(cb);
}

void Announce(const std::string& text) {
    if (auto& cb = GlobalAnnounce(); cb && !text.empty()) {
        cb(text);
    }
}

std::string Stage::SemanticTreeJson() const {
    const auto to_json = [&](const auto& self, const Node& node) -> JsonValue {
        std::vector<JsonValue> kids;
        for (const auto& child : node.Children()) {
            if (child && child->visible) {
                kids.push_back(self(self, *child));
            }
        }
        Role role = node.role;
        if (role == Role::Container && node.focusable) {
            role = Role::Button;
        }
        return JsonObject({
            {"id", JsonString(node.id)},
            {"role", JsonString(RoleName(role))},
            {"label", JsonString(node.label)},
            {"value", JsonString(node.role_value)},
            {"hint", JsonString(node.role_hint)},
            {"focused", JsonBool(node.focused)},
            {"focusable", JsonBool(node.focusable)},
            {"x", JsonNumber(static_cast<double>(node.rect.x))},
            {"y", JsonNumber(static_cast<double>(node.rect.y))},
            {"w", JsonNumber(static_cast<double>(node.rect.w))},
            {"h", JsonNumber(static_cast<double>(node.rect.h))},
            {"children", JsonArray(std::move(kids))},
        });
    };
    const Page* page = Top();
    JsonValue members = JsonObject({
        {"route", JsonString(page ? page->Route() : "")},
        {"root", page ? to_json(to_json, const_cast<Page*>(page)->Root()) : JsonObject()},
    });
    if (impl_->dialog) {
        members.members.emplace_back("dialog", JsonObject({
                                                   {"role", JsonString(RoleName(Role::Dialog))},
                                                   {"title", JsonString(impl_->dialog->title)},
                                               }));
    }
    return WriteJson(members);
}

} // namespace den::ui
