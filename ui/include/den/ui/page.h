// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "den/ui/node.h"
#include "den/ui/text_entry.h"

namespace den::ui {

class Stage;

/// A button hint shown in the bar at the bottom: the glyph of `nav` and what it does.
struct Hint {
    input::Nav nav = input::Nav::None;
    std::string text;
};

using Params = std::map<std::string, std::string>;

/// The focusable node to move to from `from` in a direction, or null. Nodes that share a
/// parent with `from` are preferred over nodes further away in the tree, so a shelf keeps
/// its focus until its end.
Node* FindFocusTarget(Node& root, Node* from, input::Nav direction);

/// One screen on the router's stack. A page builds a node tree; the kit handles focus,
/// scrolling, pointer input and drawing. A page that draws itself (the player) overrides Draw.
class Page {
public:
    virtual ~Page() = default;

    /// Fills Root(). Called when the page is first shown and again after Rebuild().
    virtual void Build() = 0;
    /// The page became the top of the stack (pushed, or the page above it was popped).
    virtual void OnShow() {}
    virtual void OnHide() {}
    /// Once per frame while on top, before layout.
    virtual void Update(Context& ctx) {}
    /// Raw events before the kit sees them; true swallows the event.
    virtual bool OnEvent(const input::Event& event) {
        return false;
    }
    /// Navigation the focused node did not use; true swallows it.
    virtual bool OnNav(input::Nav nav) {
        return false;
    }
    virtual std::vector<Hint> Hints() const;
    /// True hides the hint bar and gives the page the whole window.
    virtual bool Immersive() const {
        return false;
    }
    virtual void Draw(Context& ctx, const gfx::Rect& area);

    Node& Root() {
        return root_;
    }
    Node* Focus() const {
        return focus_;
    }
    void SetFocus(Node* node, bool scroll_to = true);
    /// Scrolls whatever holds `node` until it is in view, without moving the focus.
    void ScrollIntoView(Node* node) {
        EnsureVisible(node);
    }
    /// Rebuilds the tree before the next frame; focus returns to the node with the same id
    /// and every scrolling node that has an id stays where it was. `keep_scroll` false is
    /// for a rebuild that shows other content under the same ids.
    void Rebuild(bool keep_scroll = true) {
        rebuild_ = true;
        keep_scroll_ = keep_scroll_ && keep_scroll;
    }
    /// A press, move, release or wheel for this page from somewhere the stage does not see
    /// (a page drawn on another display). `scale` is that display's pixels per unit; OnEvent
    /// is not asked.
    void Pointer(const input::Event& event, float scale, double time);
    Stage& GetStage() const {
        return *stage_;
    }
    const std::string& Route() const {
        return route_;
    }
    std::string Param(const std::string& key) const;

private:
    friend class Stage;
    void Prepare();
    void Dispatch(const input::Event& event, float scale, double time);
    void ReleaseScrollers(double time);
    void Activate(Node* node);
    void EnsureVisible(Node* node);

    Node root_;
    Node* focus_ = nullptr;
    Stage* stage_ = nullptr;
    std::string route_;
    Params params_;
    bool built_ = false, rebuild_ = false, reveal_ = false, keep_scroll_ = true;
    float enter_ = 0;
    // Pointer state.
    Node* press_node_ = nullptr;
    Node* drag_node_ = nullptr;  // the scrolling node the gesture is locked to
    Node* value_node_ = nullptr; // the node whose value follows the finger (a slider)
    Node* orbit_node_ = nullptr; // the node being orbit-dragged (3D inspection)
    std::vector<Node*> held_;    // scrolling nodes the finger holds: stopped flings, the drag
    float press_x_ = 0, press_y_ = 0, last_x_ = 0, last_y_ = 0;
    bool pressed_ = false, dragging_ = false;
    bool stopped_fling_ = false; // the press stopped a fling, so it is not a tap
    float hold_ = 0;             // seconds the finger has rested on press_node_
    bool hold_fired_ = false;    // ... long enough: on_hold ran, the release is not a tap
};

/// The router and everything drawn above pages: hint bar, toasts, the confirm dialog.
class Stage {
public:
    using Factory = std::function<std::unique_ptr<Page>()>;

    Stage();
    ~Stage();

    void Register(const std::string& route, Factory factory);
    bool HasRoute(const std::string& route) const;
    // Navigation takes effect before the next event or frame, so it is safe from callbacks.
    void Push(const std::string& route, Params params = {});
    void Replace(const std::string& route, Params params = {});
    void Pop();
    void PopToRoot();
    Page* Top() const;
    std::size_t Depth() const;

    void Toast(std::string text, float seconds = 3.0f);
    /// A note that stays at the top until it is set again or cleared (empty text), with a bar
    /// for `fraction` (0..1; negative: none), for work that goes on behind the pages.
    void SetNote(std::string text, float fraction = -1.0f);
    /// One button in Stage::Choose.
    struct Choice {
        std::string label;
        std::function<void()> action;
    };

    /// A modal question with two or more choices. Two choices sit side by side; three or more
    /// stack vertically. Backing out closes the dialog without running any choice.
    void Choose(std::string title, std::string message, std::vector<Choice> choices, int initial = 0);
    /// A modal question. `on_yes` runs when the confirm button is chosen. The selection starts
    /// on the cancel button unless `yes_first` (for questions whose yes loses nothing). `on_no`
    /// runs when the no button is chosen, not when the question is backed out of.
    void Confirm(std::string title, std::string message, std::string yes_label,
                 std::function<void()> on_yes, std::string no_label = "Cancel", bool yes_first = false,
                 std::function<void()> on_no = {});
    /// True while a question or a text entry is open.
    bool DialogOpen() const;
    /// Opens the on-screen text entry above the page. `on_done` gets the text when the user
    /// finishes; it is not called when they back out.
    void AskText(TextRequest request, std::function<void(const std::string&)> on_done);
    bool TextEntryOpen() const;
    /// The open text entry, for the app to draw its keys on another display; else null.
    TextEntry* Entry() const;
    /// Where the keys of the text entries opened from now on come from (the platform's
    /// keyboard, the display it goes to). Without the call: the app's own keys.
    void SetKeyboard(const KeyboardSetup& setup);

    void HandleEvent(const input::Event& event);
    /// The same with the time the event happened (seconds, any steady origin); flings read
    /// the finger's speed from it.
    void HandleEvent(const input::Event& event, double time);
    /// Ticks, lays out and draws the top page and the overlays. The canvas must be begun.
    void Frame(Context& ctx);

    /// Route, focused node, dialog and toasts as JSON (the automation endpoint's "state").
    std::string StateJson() const;
    /// JSON semantic accessibility tree for the active page (automation, screen readers).
    std::string SemanticTreeJson() const;
    /// Back on the first page.
    std::function<void()> on_back_at_root;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace den::ui
