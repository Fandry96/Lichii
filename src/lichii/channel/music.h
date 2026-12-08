// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>

#include "common/common_types.h"

// Music on the Channel home: a soft ambient loop made by Lichii itself (Settings > Menu music),
// and while a game's tile is chosen, the music file set for that game in its artwork settings
// (Settings > Game music). Plays on Windows only.
namespace Channel::Music {

// The home shows (and no game is in front of it).
void SetHome(bool showing);
// The game whose tile is chosen, or 0 for none.
void SetGame(u64 program_id);
// The music settings or a game's music file changed.
void Refresh();
// Stops and lets go of the music files, so one can be replaced; Refresh plays again.
void Release();
// Whether the file opens for playback (always true where music doesn't play).
bool CanPlay(const QString& file);

} // namespace Channel::Music
