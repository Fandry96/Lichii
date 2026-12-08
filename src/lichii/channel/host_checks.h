// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Other programs on the PC that can take the controller's logo button before Lichii sees it.
namespace Channel::HostChecks {

// Steam is running; with Steam Input or "Guide button focuses Steam" it takes the button.
bool SteamRunning();

// Xbox Game Bar opens on the controller's Xbox button.
bool GameBarTakesGuide();

} // namespace Channel::HostChecks
