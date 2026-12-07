// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/pointer_math.h"

using namespace Channel::Pointer;
using Catch::Approx;

TEST_CASE("Gyro rotation moves the pointer", "[channel][pointer]") {
    const Tuning t{};
    // Turning left (positive yaw) moves left; tilting up (positive pitch) moves up.
    const Vec d = GyroDelta(1.0f, 0.5f, 0.01f, 1000.0f, t);
    REQUIRE(d.x == Approx(-16.0f));
    REQUIRE(d.y == Approx(-8.0f));
    // Tremor inside the dead zone is ignored.
    const Vec still = GyroDelta(0.01f, -0.015f, 0.01f, 1000.0f, t);
    REQUIRE(still.x == 0.0f);
    REQUIRE(still.y == 0.0f);
}

TEST_CASE("Stick fallback has a dead zone and moves up for up", "[channel][pointer]") {
    REQUIRE(StickDelta(0.1f, 0.1f, 0.016f, 1000.0f).x == 0.0f);
    const Vec right = StickDelta(1.0f, 0.0f, 0.1f, 1000.0f);
    REQUIRE(right.x == Approx(110.0f));
    REQUIRE(right.y == Approx(0.0f).margin(1e-4));
    const Vec up = StickDelta(0.0f, 1.0f, 0.1f, 1000.0f);
    REQUIRE(up.y < 0.0f);
    REQUIRE(DeadZone(0.5f, 0.2f) == Approx(0.375f));
    REQUIRE(DeadZone(-1.0f, 0.2f) == Approx(-1.0f));
}

TEST_CASE("Pointer is smoothed, clamped and recentred", "[channel][pointer]") {
    const Vec s = Smooth({0, 0}, {10, -10}, Tuning{.smoothing = 0.5f});
    REQUIRE(s.x == Approx(5.0f));
    REQUIRE(s.y == Approx(-5.0f));
    const Vec c = Clamp({-50, 5000}, 1280, 720);
    REQUIRE(c.x == 0.0f);
    REQUIRE(c.y == 719.0f);
    REQUIRE(Centre(1280, 720).x == 640.0f);
    // A big swing stops at the window edge.
    const auto step = Advance({1270, 360}, {}, true, -50.0f, 0.0f, 0, 0, 0.016f, 1280, 720,
                              Tuning{.smoothing = 1.0f});
    REQUIRE(step.position.x == 1279.0f);
    // Without gyro, the stick still moves it.
    const auto stick = Advance({640, 360}, {}, false, 9.0f, 9.0f, 1.0f, 0, 0.1f, 1280, 720,
                               Tuning{.smoothing = 1.0f});
    REQUIRE(stick.position.x > 640.0f);
    REQUIRE(stick.position.y == Approx(360.0f));
}

TEST_CASE("Pointers stay inactive while a game is running", "[channel][pointer]") {
    REQUIRE_FALSE(PointersActive(EmulationState::Running));
    REQUIRE(PointersActive(EmulationState::Stopped));
    REQUIRE(PointersActive(EmulationState::Paused));
    REQUIRE(PointersActive(EmulationState::Suspended));
}
