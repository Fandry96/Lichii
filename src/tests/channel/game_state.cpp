// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "lichii/channel/game_state.h"

using namespace Channel::GameState;

TEST_CASE("Guide button pauses and resumes", "[channel][game_state]") {
    auto r = Transition(State::Stopped, Event::Start);
    REQUIRE(r.state == State::Running);
    r = Transition(r.state, Event::GuidePress);
    REQUIRE(r.state == State::Paused);
    REQUIRE(r.show_overlay);
    // A second press closes the overlay and resumes.
    r = Transition(r.state, Event::GuidePress);
    REQUIRE(r.state == State::Running);
    REQUIRE_FALSE(r.show_overlay);
    // With no game the button does nothing.
    REQUIRE(Transition(State::Stopped, Event::GuidePress).state == State::Stopped);
}

TEST_CASE("Home suspends; resume and close end the suspension", "[channel][game_state]") {
    auto r = Transition(State::Paused, Event::GoHome);
    REQUIRE(r.state == State::Suspended);
    REQUIRE_FALSE(r.stop_current);
    // The guide button does not wake a suspended game.
    REQUIRE(Transition(State::Suspended, Event::GuidePress).state == State::Suspended);
    REQUIRE(Transition(State::Suspended, Event::Resume).state == State::Running);
    const auto closed = Transition(State::Suspended, Event::Close);
    REQUIRE(closed.state == State::Stopped);
    REQUIRE(closed.stop_current);
    REQUIRE(Transition(State::Paused, Event::Close).stop_current);
    // Home only works from the pause overlay.
    REQUIRE(Transition(State::Running, Event::GoHome).state == State::Running);
}

TEST_CASE("Starting another game while one is suspended asks first", "[channel][game_state]") {
    const auto ask = Transition(State::Suspended, Event::StartOther);
    REQUIRE(ask.state == State::Suspended);
    REQUIRE(ask.ask_to_switch);
    REQUIRE_FALSE(ask.stop_current);
    const auto yes = ConfirmSwitch(ask.state);
    REQUIRE(yes.state == State::Running);
    REQUIRE(yes.stop_current);
    // Without a suspended game it just starts.
    REQUIRE(Transition(State::Stopped, Event::StartOther).state == State::Running);
    REQUIRE_FALSE(Transition(State::Stopped, Event::StartOther).ask_to_switch);
    REQUIRE_FALSE(ConfirmSwitch(State::Stopped).stop_current);
}

TEST_CASE("A game running in its own window is asked about too", "[channel][game_state]") {
    // The home stays visible behind a game in its own window, so a tile can be chosen there.
    for (const auto state : {State::Running, State::Paused}) {
        const auto ask = Transition(state, Event::StartOther);
        REQUIRE(ask.state == state);
        REQUIRE(ask.ask_to_switch);
        REQUIRE_FALSE(ask.stop_current);
        REQUIRE(ConfirmSwitch(state).stop_current);
        REQUIRE(ConfirmSwitch(state).state == State::Running);
    }
}

TEST_CASE("A game that quits by itself always lands on Stopped", "[channel][game_state]") {
    REQUIRE(Transition(State::Suspended, Event::Stopped).state == State::Stopped);
    REQUIRE(Transition(State::Running, Event::Stopped).state == State::Stopped);
}
