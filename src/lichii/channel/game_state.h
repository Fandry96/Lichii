// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The game's life as the Channel home sees it, free of Qt so it can be unit-tested. Only one game
// runs at a time; a suspended game stays paused in memory until it resumes or closes.
namespace Channel::GameState {

enum class State { Stopped, Running, Paused, Suspended };

enum class Event {
    Start,      // A game was chosen while none runs.
    GuidePress, // The controller's logo button, or the fallback chord.
    Resume,     // Resume on the pause overlay or the suspended game's banner.
    Close,      // Close game, after the confirmation.
    GoHome,     // Home on the pause overlay.
    StartOther, // A different game was chosen while one is open: suspended, or running in a
                // window of its own with the home behind it.
    Stopped,    // Emulation ended by itself (the game quit, or a crash).
};

struct Result {
    State state;
    bool ask_to_switch = false; // Ask "Close <open game> and start <new>?" first.
    bool stop_current = false;  // The running or suspended game must be shut down.
    bool show_overlay = false;  // The "Game paused" overlay is up.
};

[[nodiscard]] constexpr Result Transition(State state, Event event) {
    switch (event) {
    case Event::Stopped:
        return {State::Stopped};
    case Event::Start:
        return state == State::Stopped ? Result{State::Running}
                                       : Result{state, false, false, state == State::Paused};
    case Event::GuidePress:
        if (state == State::Running) {
            return {State::Paused, false, false, true};
        }
        if (state == State::Paused) {
            return {State::Running};
        }
        return {state};
    case Event::Resume:
        return state == State::Paused || state == State::Suspended ? Result{State::Running}
                                                                   : Result{state};
    case Event::Close:
        return state == State::Stopped ? Result{State::Stopped}
                                       : Result{State::Stopped, false, true};
    case Event::GoHome:
        return state == State::Paused ? Result{State::Suspended} : Result{state};
    case Event::StartOther:
        if (state == State::Stopped) {
            return {State::Running};
        }
        return {state, true, false, state == State::Paused};
    }
    return {state};
}

// After the user agreed to switch games: the open one closes and the new one runs.
[[nodiscard]] constexpr Result ConfirmSwitch(State state) {
    return state != State::Stopped ? Result{State::Running, false, true} : Result{state};
}

} // namespace Channel::GameState
