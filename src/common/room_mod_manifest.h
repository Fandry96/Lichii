// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Common::RoomModManifest {

inline constexpr std::size_t kMaxRoomMods = 32;
inline constexpr std::size_t kMaxModNameLength = 64;
inline constexpr std::size_t kMaxRawModInputBytes = 1024;
inline constexpr std::size_t kMaxRawModArrayItems = 256;
inline constexpr u32 kPacketMagic = 0x4D4F4453U; // 'MODS'

enum class CompatibilityStatus {
    NoModsAdvertised,
    Compatible,
    Mismatch,
    Incomplete, ///< Either manifest was truncated past kMaxRoomMods, so full match cannot be proven.
};

struct CompatibilityDiff {
    CompatibilityStatus status{CompatibilityStatus::NoModsAdvertised};
    bool truncated{false};
    std::vector<std::string> matched;
    std::vector<std::string> missing; ///< Advertised by room, absent locally.
    std::vector<std::string> extra;   ///< Active locally, not advertised by room.
};

/// Sanitizes, deduplicates (case-insensitively), sorts, and optionally bounds a list of mod names
/// for safe network advertisement and display. Sets `*out_truncated` to true if distinct
/// entries were discarded to enforce `kMaxRoomMods` (when `enforce_cap` is true).
[[nodiscard]] std::vector<std::string> SanitizeModList(std::span<const std::string> raw_mods,
                                                       bool* out_truncated = nullptr,
                                                       bool enforce_cap = true);

/// Enumerates active (non-disabled) mod folders and root `cheat_*` files for `title_id`
/// (and optional `parent_title_id` for child programs) under `<load_dir>/<TITLE_ID>/`,
/// plus active SDMC LayeredFS/ExeFS mods under `<sdmc_load_dir>/<TITLE_ID>/` unless `"SDMC"`
/// is disabled. Sets `*out_truncated` to true if distinct mods exceeded `kMaxRoomMods` when
/// `enforce_cap` is true.
[[nodiscard]] std::vector<std::string> CollectActiveGameMods(
    const std::filesystem::path& load_dir, u64 title_id,
    std::span<const std::string> disabled_addons, bool online_service_redirect_enabled = true,
    std::optional<u64> parent_title_id = std::nullopt, bool* out_truncated = nullptr,
    const std::filesystem::path& sdmc_load_dir = {}, bool enforce_cap = true);

/// Compares a room's advertised mods against the local player's active mods (case-insensitively).
/// When `room_has_manifest` is true with an empty `room_mods` list, the room is treated as an
/// explicitly-advertised 0-mod vanilla host (flagging extra local mods as `Mismatch`).
/// Never reports `Compatible` if either manifest was truncated, and never reports names omitted
/// due to truncation on one side as confirmed `missing` or `extra`.
[[nodiscard]] CompatibilityDiff CompareMods(std::span<const std::string> room_mods,
                                            std::span<const std::string> local_mods,
                                            bool room_truncated = false,
                                            bool local_truncated = false,
                                            bool room_has_manifest = false);

} // namespace Common::RoomModManifest
