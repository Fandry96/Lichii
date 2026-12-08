// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/grid_math.h"

using namespace Channel::Grid;

TEST_CASE("Channel home grid fits the window and honours the settings", "[channel][grid]") {
    // Automatic: five by three when there is room, fewer as the window shrinks, never zero.
    REQUIRE(FitShape(1000, 600, 0, 0, 20).columns == 5);
    REQUIRE(FitShape(1000, 600, 0, 0, 20).rows == 3);
    REQUIRE(FitShape(400, 250, 0, 0, 20).columns == 2);
    REQUIRE(FitShape(400, 250, 0, 0, 20).rows == 2);
    REQUIRE(FitShape(100, 80, 0, 0, 20).columns == 1);
    REQUIRE(FitShape(100, 80, 0, 0, 20).rows == 1);
    // Asked-for columns and rows, up to six by four.
    REQUIRE(FitShape(1000, 600, 6, 4, 20).columns == 6);
    REQUIRE(FitShape(1000, 600, 6, 4, 20).rows == 4);
    REQUIRE(FitShape(2000, 1000, 9, 9, 20).columns == 6);
    REQUIRE(FitShape(2000, 1000, 9, 9, 20).rows == 4);
    // A small grid area still shrinks what was asked for.
    REQUIRE(FitShape(300, 150, 6, 4, 20).columns == 3);
    REQUIRE(FitShape(300, 150, 6, 4, 20).rows == 2);
}

TEST_CASE("Channel always has two screens and grows with the games", "[channel][grid]") {
    REQUIRE(PageCount(0, {4, 3}) == 2);
    REQUIRE(PageCount(12, {4, 3}) == 2);
    REQUIRE(PageCount(24, {4, 3}) == 2);
    REQUIRE(PageCount(25, {4, 3}) == 3);
    REQUIRE(PageCount(49, {4, 3}) == 5);
}

TEST_CASE("Channel grid cursor stays on its page and reaches arrows, header and bar",
          "[channel][grid]") {
    const Shape s{4, 3};
    REQUIRE(Step(0, 30, s, Move::Right).index == 1);
    REQUIRE(Step(5, 30, s, Move::Up).index == 1);
    REQUIRE(Step(1, 30, s, Move::Down).index == 5);
    // Edges lead to the page arrows instead of jumping pages.
    REQUIRE(Step(4, 30, s, Move::Left).exit == Exit::LeftArrow);
    REQUIRE(Step(3, 30, s, Move::Right).exit == Exit::RightArrow);
    REQUIRE(Step(12, 30, s, Move::Left).exit == Exit::LeftArrow);
    REQUIRE(Step(12, 13, s, Move::Right).exit == Exit::RightArrow); // last tile
    // Top row goes up to the header, bottom row down to the bar.
    REQUIRE(Step(2, 30, s, Move::Up).exit == Exit::Top);
    REQUIRE(Step(9, 30, s, Move::Down).exit == Exit::Bar);
    REQUIRE(Step(2, 5, s, Move::Down).exit == Exit::Bar);
    REQUIRE(Step(0, 5, s, Move::Down).index == 4);
    // Empty grid.
    REQUIRE(Step(0, 0, s, Move::Right).exit == Exit::RightArrow);
    REQUIRE(Step(0, 0, s, Move::Down).exit == Exit::Bar);
}

TEST_CASE("Entering a page keeps the slot where it can", "[channel][grid]") {
    const Shape s{4, 3};
    REQUIRE(EnterPage(1, 5, 30, s) == 17);
    REQUIRE(EnterPage(1, 11, 14, s) == 13); // short page: its last tile
    REQUIRE(EnterPage(1, 0, 12, s) == -1);  // empty second screen
    REQUIRE(EnterPage(0, 0, 0, s) == -1);
}
