// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "stream_ime.h"

using namespace den::app;

TEST_CASE("ComputeRemoteTextDiff handles ASCII edits, autocorrect, and multi-byte UTF-8") {
    {
        const auto d = ComputeRemoteTextDiff("", "hello");
        CHECK(d.backspaces == 0);
        CHECK(d.insert_utf8 == "hello");
    }
    {
        const auto d = ComputeRemoteTextDiff("hello", "hell");
        CHECK(d.backspaces == 1);
        CHECK(d.insert_utf8.empty());
    }
    {
        const auto d = ComputeRemoteTextDiff("teh", "the");
        CHECK(d.backspaces == 2);
        CHECK(d.insert_utf8 == "he");
    }
    {
        // Spanish accented character (2-byte UTF-8) deleted as 1 code point.
        const auto d = ComputeRemoteTextDiff("caf\xC3\xA9", "caf");
        CHECK(d.backspaces == 1);
        CHECK(d.insert_utf8.empty());
    }
    {
        // Changing accented suffix preserves prefix without splitting UTF-8 sequences.
        const auto d = ComputeRemoteTextDiff("ni\xC3\xB1o", "ni\xC3\xB1" "a");
        CHECK(d.backspaces == 1);
        CHECK(d.insert_utf8 == "a");
    }
    {
        // 4-byte emoji counts as 1 UTF-8 code point backspace.
        const auto d = ComputeRemoteTextDiff("hi\xF0\x9F\x98\x80", "hi!");
        CHECK(d.backspaces == 1);
        CHECK(d.insert_utf8 == "!");
    }
}

TEST_CASE("ComputeKeyboardVideoPanY shifts obscured fields above keyboard cleanly") {
    ViewportPanParams base;
    base.area_y = 0.0f;
    base.area_h = 1000.0f;
    base.video_y = 0.0f;
    base.video_h = 1000.0f;

    // No keyboard shown -> no shift.
    base.covered_share = 0.0f;
    base.field_top_norm = 0.80f;
    base.field_bottom_norm = 0.86f;
    CHECK(ComputeKeyboardVideoPanY(base) == 0.0f);

    // Field already above keyboard (kb top at 550, margin 28 -> visible_bottom 522).
    base.covered_share = 0.45f;
    base.field_top_norm = 0.20f;
    base.field_bottom_norm = 0.26f;
    CHECK(ComputeKeyboardVideoPanY(base) == 0.0f);

    // Bottom field obscured -> shifts up so field_bottom lands at visible_bottom (522).
    base.field_top_norm = 0.80f;
    base.field_bottom_norm = 0.86f;
    CHECK(ComputeKeyboardVideoPanY(base) == Catch::Approx(-338.0f));

    // Tall field cannot push its top past area_y + margin (28).
    base.field_top_norm = 0.05f;
    base.field_bottom_norm = 0.85f;
    CHECK(ComputeKeyboardVideoPanY(base) == Catch::Approx(-22.0f));

    // Smooth step approaches target and snaps inside 0.5 px.
    const float mid = StepViewportPanY(0.0f, -300.0f, 0.05f);
    CHECK(mid < 0.0f);
    CHECK(mid > -300.0f);
    CHECK(StepViewportPanY(-299.7f, -300.0f, 0.016f) == -300.0f);
}
