// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Network {

class Packet;

inline constexpr u32 kMaxWireModStringBytes = 1024;

/// Appends the optional backward-compatible mod manifest trailer to an IdRoomInformation packet.
/// Writes nothing if `mod_list` is empty and not truncated (preserving byte-for-byte legacy compatibility).
void WriteRoomModManifestTail(Packet& packet, u64 preferred_game_id,
                              std::span<const std::string> mod_list, bool truncated = false);

/// Reads the optional backward-compatible mod manifest trailer from an IdRoomInformation packet.
/// Leaves `preferred_game_id` unchanged, clears `out_mod_list`, and sets `*out_truncated` to false
/// for legacy packets with no tail.
void ReadRoomModManifestTail(Packet& packet, u64& preferred_game_id,
                             std::vector<std::string>& out_mod_list,
                             bool* out_truncated = nullptr);

} // namespace Network
