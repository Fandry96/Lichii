// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/order.h"

namespace {
const std::vector<std::string> paths{"c.nsp", "a.nsp", "d.nsp", "b.nsp"};
const auto by_title = [](int a, int b) { return paths[a] < paths[b]; };
} // namespace

TEST_CASE("Games are in play order by default", "[channel][order]") {
    const std::vector<std::string> recent{"d.nsp", "c.nsp"};
    const auto order = Channel::Order::Arrange(paths, recent, std::string{}, true, by_title);
    // d and c by last played, then a and b by title.
    REQUIRE(order == std::vector<int>{2, 0, 1, 3});
}

TEST_CASE("Auto order off sorts by title", "[channel][order]") {
    const std::vector<std::string> recent{"d.nsp", "c.nsp"};
    const auto order = Channel::Order::Arrange(paths, recent, std::string{}, false, by_title);
    REQUIRE(order == std::vector<int>{1, 3, 0, 2});
}

TEST_CASE("The game being played is always first", "[channel][order]") {
    const std::vector<std::string> recent{"d.nsp", "c.nsp"};
    REQUIRE(Channel::Order::Arrange(paths, recent, std::string{"b.nsp"}, false, by_title).front() ==
            3);
    REQUIRE(Channel::Order::Arrange(paths, recent, std::string{"a.nsp"}, true, by_title).front() ==
            1);
}

TEST_CASE("A rearranged order keeps the pinned game first", "[channel][order]") {
    const std::string blank{"#blank"};
    const std::vector<std::string> custom{"b.nsp", "c.nsp"};
    // b and c as placed, then the rest (a, d) by title.
    REQUIRE(Channel::Order::ArrangeWithGaps(paths, custom, std::string{}, blank, by_title) ==
            std::vector<int>{3, 0, 1, 2});
    // The pinned game comes first even when it was placed later.
    REQUIRE(Channel::Order::ArrangeWithGaps(paths, custom, std::string{"c.nsp"}, blank,
                                            by_title) == std::vector<int>{0, 3, 1, 2});
}

TEST_CASE("Empty places the player left stay where they were", "[channel][order]") {
    const std::string blank{"#blank"};
    const std::vector<std::string> custom{"c.nsp", "#blank", "a.nsp", "#blank", "#blank"};
    // c, a gap, a, then the rest (b, d) by title; the gaps at the end are dropped.
    REQUIRE(Channel::Order::ArrangeWithGaps(paths, custom, std::string{"c.nsp"}, blank,
                                            by_title) == std::vector<int>{0, -1, 1, 3, 2});
    // Without a pinned game a leading gap is dropped too.
    const std::vector<std::string> leading{"#blank", "d.nsp"};
    REQUIRE(Channel::Order::ArrangeWithGaps(paths, leading, std::string{}, blank, by_title) ==
            std::vector<int>{2, 1, 3, 0});
}
