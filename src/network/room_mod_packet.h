// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Network {

class Packet;

/// Appends the optional backward-compatible mod manifest trailer to an IdRoomInformation packet.
/// Writes nothing if `mod_list` is empty (preserving byte-for-byte legacy compatibility).
void WriteRoomModManifestTail(Packet& packet, u64 preferred_game_id,
                              std::span<const std::string> mod_list);

/// Reads the optional backward-compatible mod manifest trailer from an IdRoomInformation packet.
/// Leaves `preferred_game_id` unchanged and clears `out_mod_list` for legacy packets with no tail.
void ReadRoomModManifestTail(Packet& packet, u64& preferred_game_id,
                             std::vector<std::string>& out_mod_list);

} // namespace Network
