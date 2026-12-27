// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <vector>

#include <QString>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace MultiplayerModManifest {

/// Collects active (non-disabled) local mods for `game_id` (and its parent title if `system`
/// is non-null) across both LoadDir and SDMC atmosphere/contents.
[[nodiscard]] std::vector<std::string> CollectLocalGameMods(const Core::System* system, u64 game_id,
                                                            bool* out_truncated = nullptr,
                                                            bool enforce_cap = false);

/// Joins mod names with `", "` for display in tooltips and summaries.
[[nodiscard]] QString JoinModNames(const std::vector<std::string>& items);

} // namespace MultiplayerModManifest
