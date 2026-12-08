// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <memory>
#include <optional>

#include "lichii/channel/players.h"
#include "lichii/util/controller_navigation.h"

namespace Core::HID {
class HIDCore;
}

// The sticks of the player records as far as they move for their own players. A stick made from
// buttons with a part on another player's controller (Players::OthersStickParts) is read part by
// part, through input devices of its own, so that player's direction doesn't cancel the opposite
// one and their modifier doesn't shorten the stick. Records 0 to 7 of Settings::values.players are
// players 1 to 8; record 8, the handheld, is player 1.
namespace Channel::OwnSticks {

// Keeps the reader up to date with the player records while a returned handle lives: now, then a
// few times a second. When the last handle goes, every input device it made is let go. GUI
// thread only. `hid_core` holds the emulated controllers, which it follows through their reloads.
[[nodiscard]] std::shared_ptr<void> Use(Core::HID::HIDCore& hid_core);

// Brings the reader up to date with the player records now, while a handle lives. GUI thread only.
void Refresh();

// Where stick `stick` of record `record` points for its player, when that isn't the emulated
// stick: a stick on another player's controller doesn't move, and a stick made from buttons with
// a part there moves by this player's parts alone (Players::OwnButtonStick). Empty for any other
// stick, which is this player's as the emulated controller has it. Any thread.
std::optional<Players::OwnStick> Read(std::size_t record, std::size_t stick);

// A ControllerNavigation::StickReader that reads through Read, with a handle of its own.
ControllerNavigation::StickReader ForNavigation(Core::HID::HIDCore& hid_core);

} // namespace Channel::OwnSticks
