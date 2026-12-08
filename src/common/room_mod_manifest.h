// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Common::RoomModManifest {

inline constexpr std::size_t kMaxRoomMods = 32;
inline constexpr std::size_t kMaxModNameLength = 64;
inline constexpr u32 kPacketMagic = 0x4D4F4453U; // 'MODS'

enum class CompatibilityStatus {
    NoModsAdvertised,
    Compatible,
    Mismatch,
};

struct CompatibilityDiff {
    CompatibilityStatus status{CompatibilityStatus::NoModsAdvertised};
    std::vector<std::string> matched;
    std::vector<std::string> missing; ///< Advertised by room, absent locally.
    std::vector<std::string> extra;   ///< Active locally, not advertised by room.
};

/// Sanitizes, deduplicates (case-insensitively), sorts, and bounds a list of mod names
/// for safe network advertisement and display.
[[nodiscard]] std::vector<std::string> SanitizeModList(std::span<const std::string> raw_mods);

/// Enumerates active (non-disabled) mod folders and root `cheat_*` files for `title_id`
/// under `<load_dir>/<TITLE_ID>/`.
[[nodiscard]] std::vector<std::string> CollectActiveGameMods(
    const std::filesystem::path& load_dir, u64 title_id,
    std::span<const std::string> disabled_addons, bool online_service_redirect_enabled = true);

/// Compares a room's advertised mods against the local player's active mods (case-insensitively).
[[nodiscard]] CompatibilityDiff CompareMods(std::span<const std::string> room_mods,
                                            std::span<const std::string> local_mods);

} // namespace Common::RoomModManifest
