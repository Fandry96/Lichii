// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <nlohmann/json_fwd.hpp>

#include "common/announce_multiplayer_room.h"

namespace AnnounceMultiplayerRoom {

void to_json(nlohmann::json& json, const Room& room);
void from_json(const nlohmann::json& json, Room& room);

} // namespace AnnounceMultiplayerRoom
