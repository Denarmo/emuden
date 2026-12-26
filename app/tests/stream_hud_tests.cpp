// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>

#include "stream_hud.h"

using namespace den::app;

TEST_CASE("StreamHudHistory samples on 50 ms cadence, caps catch-up, and wraps in order") {
    StreamHudHistory h;
    CHECK(h.Count() == 0);
    CHECK(h.CeilingMs() == Catch::Approx(33.3f));

    h.Sample(1.00, 8.3f, 12.0f);
    CHECK(h.Count() == 1);
    CHECK(h.FrameMsAt(0) == Catch::Approx(8.3f));
    CHECK(h.N2gMsAt(0) == Catch::Approx(12.0f));

    // Ignored before the next 50 ms tick.
    h.Sample(1.02, 16.6f, 20.0f);
    h.Sample(1.049, 25.0f, 22.0f);
    CHECK(h.Count() == 1);

    h.Sample(1.05, 9.5f, 14.0f);
    CHECK(h.Count() == 2);
    CHECK(h.FrameMsAt(1) == Catch::Approx(9.5f));

    // Large stall catches up by at most 4 samples.
    h.Sample(2.00, 11.0f, 15.0f);
    CHECK(h.Count() == 6);
    CHECK(h.FrameMsAt(5) == Catch::Approx(11.0f));

    // Push past kSamples to verify ring wrap preserves oldest-to-newest ordering.
    for (int i = 0; i < static_cast<int>(StreamHudHistory::kSamples) + 5; ++i) {
        h.Sample(2.05 + i * 0.05, static_cast<float>(i), static_cast<float>(i) + 1.0f);
    }
    CHECK(h.Count() == StreamHudHistory::kSamples);
    CHECK(h.FrameMsAt(StreamHudHistory::kSamples - 1) ==
          Catch::Approx(static_cast<float>(StreamHudHistory::kSamples + 4)));
    CHECK(h.FrameMsAt(0) == Catch::Approx(5.0f));

    // Non-finite and negative values clamp cleanly to 0.
    h.Reset();
    CHECK(h.Count() == 0);
    h.Sample(3.0, -5.0f, std::numeric_limits<float>::quiet_NaN());
    CHECK(h.Count() == 1);
    CHECK(h.FrameMsAt(0) == 0.0f);
    CHECK(h.N2gMsAt(0) == 0.0f);
}

TEST_CASE("StreamHudHistory scales ceiling up immediately and steps down with hysteresis") {
    StreamHudHistory h;
    double t = 0.0;
    h.Sample(t, 8.0f, 10.0f);
    CHECK(h.CeilingMs() == Catch::Approx(33.3f));

    // Exceeds 90% of 33.3 (29.97) -> snaps straight to 50.0.
    t += 0.05;
    h.Sample(t, 31.0f, 10.0f);
    CHECK(h.CeilingMs() == Catch::Approx(50.0f));

    // Exceeds 90% of 50.0 (45.0) -> snaps straight to 100.0.
    t += 0.05;
    h.Sample(t, 12.0f, 46.0f);
    CHECK(h.CeilingMs() == Catch::Approx(100.0f));

    // Exceeds 90% of 100.0 (90.0) -> snaps straight to 200.0.
    t += 0.05;
    h.Sample(t, 95.0f, 10.0f);
    CHECK(h.CeilingMs() == Catch::Approx(200.0f));

    // Still holds high ceiling while the old spike remains in the ring.
    t += 0.05;
    h.Sample(t, 10.0f, 10.0f);
    CHECK(h.CeilingMs() == Catch::Approx(200.0f));

    // Fill the ring with 20 ms samples: < 55% of 100 (55) and < 55% of 50 (27.5),
    // but >= 55% of 33.3 (18.315), so it settles at 50.0 instead of dropping to 33.3.
    for (std::size_t i = 0; i < StreamHudHistory::kSamples; ++i) {
        t += 0.05;
        h.Sample(t, 20.0f, 15.0f);
    }
    CHECK(h.CeilingMs() == Catch::Approx(50.0f));

    // Drop below 55% of 33.3 across the entire ring -> returns to 33.3.
    for (std::size_t i = 0; i < StreamHudHistory::kSamples; ++i) {
        t += 0.05;
        h.Sample(t, 8.0f, 10.0f);
    }
    CHECK(h.CeilingMs() == Catch::Approx(33.3f));
}

TEST_CASE("ComputeLockedHudWidth and HudGraphY clamp safely") {
    CHECK(ComputeLockedHudWidth(100.0f, 120.0f, 800.0f) == Catch::Approx(320.0f));
    CHECK(ComputeLockedHudWidth(410.0f, 390.0f, 800.0f) == Catch::Approx(434.0f));
    CHECK(ComputeLockedHudWidth(500.0f, 400.0f, 300.0f) == Catch::Approx(300.0f));

    CHECK(HudGraphY(0.0f, 50.0f, 10.0f, 60.0f) == Catch::Approx(60.0f));
    CHECK(HudGraphY(25.0f, 50.0f, 10.0f, 60.0f) == Catch::Approx(35.0f));
    CHECK(HudGraphY(50.0f, 50.0f, 10.0f, 60.0f) == Catch::Approx(10.0f));
    CHECK(HudGraphY(120.0f, 50.0f, 10.0f, 60.0f) == Catch::Approx(10.0f));
    CHECK(HudGraphY(-10.0f, 50.0f, 10.0f, 60.0f) == Catch::Approx(60.0f));
    CHECK(HudGraphY(10.0f, 0.0f, 10.0f, 60.0f) == Catch::Approx(60.0f));
}
