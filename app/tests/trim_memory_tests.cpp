// SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "den/platform/lifecycle.h"

using namespace den::pal;

TEST_CASE("lifecycle trim request defaults to None and heap trim is safe") {
    CHECK(TakeTrimRequest() == TrimLevel::None);
    TrimHeap();
    CHECK(TakeTrimRequest() == TrimLevel::None);
}
