// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/launcher_style.h"

TEST_CASE("Style chooser appears once per release", "[channel][launcher_style]") {
    using Channel::NeverAsked;
    using Channel::ShouldAskLauncherStyle;
    // First start of any build.
    REQUIRE(ShouldAskLauncherStyle(457, NeverAsked, false, true));
    REQUIRE(ShouldAskLauncherStyle(0, NeverAsked, false, true));
    // Same release again: never.
    REQUIRE_FALSE(ShouldAskLauncherStyle(457, 457, false, true));
    REQUIRE_FALSE(ShouldAskLauncherStyle(0, 0, false, true));
    // A new release asks again, in either direction.
    REQUIRE(ShouldAskLauncherStyle(458, 457, false, true));
    REQUIRE(ShouldAskLauncherStyle(457, 458, false, true));
    REQUIRE(ShouldAskLauncherStyle(0, 457, false, true));
    // Never while a game is launched from the command line.
    REQUIRE_FALSE(ShouldAskLauncherStyle(457, NeverAsked, true, true));
    REQUIRE_FALSE(ShouldAskLauncherStyle(458, 457, true, true));
}

TEST_CASE("Other home screens stay hidden until turned on", "[channel][launcher_style]") {
    using Channel::EffectiveLauncherStyle;
    using Channel::NeverAsked;
    using Channel::ShouldAskLauncherStyle;
    // Off (the default): no chooser on a first start or at a release change.
    REQUIRE_FALSE(ShouldAskLauncherStyle(457, NeverAsked, false, false));
    REQUIRE_FALSE(ShouldAskLauncherStyle(458, 457, false, false));
    // A saved Basic or Channel style is not used while off.
    enum class Style { Classic, Spotlight, Channel };
    REQUIRE(EffectiveLauncherStyle(Style::Channel, Style::Spotlight, false) == Style::Spotlight);
    REQUIRE(EffectiveLauncherStyle(Style::Classic, Style::Spotlight, false) == Style::Spotlight);
    // On: the saved style and the chooser work as before.
    REQUIRE(EffectiveLauncherStyle(Style::Channel, Style::Spotlight, true) == Style::Channel);
    REQUIRE(ShouldAskLauncherStyle(457, NeverAsked, false, true));
}
