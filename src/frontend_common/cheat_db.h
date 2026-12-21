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

namespace FrontendCommon::CheatDb {

inline constexpr std::string_view kDefaultDatabaseBaseUrl =
    "https://raw.githubusercontent.com/HamletDuFromage/switch-cheats-db/master/cheats";

inline constexpr std::size_t kMaxCatalogBytes = 4U * 1024U * 1024U; // 4 MiB
inline constexpr std::size_t kMaxCheatsPerBuild = 512U;
inline constexpr std::size_t kMaxPackNameLength = 64U;

struct CheatItem {
    std::string name;
    std::string code;
    bool is_master{false};
};

struct BuildCheats {
    std::string build_id;
    std::vector<CheatItem> cheats;
};

struct TitleCheatCatalog {
    std::string title_id;
    std::string attribution;
    std::vector<BuildCheats> builds;
};

struct ParseResult {
    bool ok{false};
    TitleCheatCatalog catalog;
    std::size_t skipped_invalid_cheats{};
    std::string error;
};

struct InstallResult {
    bool ok{false};
    std::filesystem::path installed_file;
    std::string pack_name;
    std::size_t cheat_count{};
    std::size_t opcode_count{};
    std::size_t combined_opcode_count{};
    std::string error;
};

/// Validates and normalizes a 16-hex-character Switch Title ID to uppercase.
[[nodiscard]] std::optional<std::string> NormalizeTitleId(std::string_view raw);

/// Validates and normalizes a 16- or 64-hex-character Build ID to the 16-character
/// uppercase prefix used by Atmosphère / Lichii cheat filenames (<build_id>.txt).
[[nodiscard]] std::optional<std::string> NormalizeBuildId(std::string_view raw);

/// Sanitizes a user-supplied pack folder name so it is safe on Windows, macOS, and Linux,
/// never splits a UTF-8 codepoint, and cannot escape the game's load directory.
[[nodiscard]] std::string SanitizePackName(std::string_view raw);

/// Returns true iff `url` uses HTTPS with a non-empty host, or HTTP strictly for
/// `localhost` or `127.0.0.1` (with an optional `:port`).
[[nodiscard]] bool IsAllowedCatalogUrl(std::string_view url);

/// Returns true iff redirecting a catalog fetch from `current_url` to `target_url` is safe:
/// both URLs must pass `IsAllowedCatalogUrl`, `https` may never downgrade to `http`, and
/// redirects from a non-loopback origin (or cross-origin redirects) to loopback, private,
/// link-local, or unspecified hosts are rejected.
[[nodiscard]] bool IsAllowedCatalogRedirectUrl(std::string_view current_url,
                                               std::string_view target_url);

/// Builds `<base_url>/<TITLE_ID>.json` after verifying `base_url` passes `IsAllowedCatalogUrl`.
[[nodiscard]] std::optional<std::string> BuildCatalogUrl(std::string_view base_url,
                                                         std::string_view title_id);

/// Parses a Switch cheat database `<TITLE_ID>.json` payload into validated cheat builds.
[[nodiscard]] ParseResult ParseTitleCatalogJson(std::string_view json_text,
                                                std::string_view expected_title_id);

/// Finds the build entry matching `build_id` (normalizing 16- or 64-char hex inputs).
[[nodiscard]] const BuildCheats* FindMatchingBuild(const TitleCheatCatalog& catalog,
                                                   std::string_view build_id);

/// Formats selected cheats into an Atmosphère/Lichii text cheat buffer (master codes first).
[[nodiscard]] std::string FormatCheatFile(std::span<const CheatItem> selected_cheats);

/// Resolves the validated destination path
/// `<load_root>/<TITLE_ID>/<sanitized_pack>/cheats/<BUILD_ID>.txt` if all inputs are valid.
[[nodiscard]] std::optional<std::filesystem::path> ResolveCheatFilePath(
    const std::filesystem::path& load_root, std::string_view title_id, std::string_view build_id,
    std::string_view pack_name);

/// Finds an existing cheat file for `title_id` + `build_id` inside `pack_name`'s `cheats`
/// directory, checking both `<BUILD_ID>.txt` and any differently-cased `<build_id>.txt`.
[[nodiscard]] std::optional<std::filesystem::path> FindExistingCheatFilePath(
    const std::filesystem::path& load_root, std::string_view title_id, std::string_view build_id,
    std::string_view pack_name);

/// Counts total enabled cheat VM opcode words from other enabled packs for the same title+build
/// (including inherited packs under `load/<parent_title_id>` when `parent_title_id != 0` and
/// differs from `title_id`, matching `PatchManager::CreateCheatList`).
[[nodiscard]] std::size_t CountOtherEnabledPackOpcodes(
    const std::filesystem::path& load_root, std::string_view title_id, std::string_view build_id,
    std::string_view exclude_pack_name, std::span<const std::string> disabled_addons = {},
    u64 parent_title_id = 0);

/// Atomically installs selected cheats into
/// `<load_root>/<TITLE_ID>/<sanitized_pack>/cheats/<BUILD_ID>.txt` after validating that
/// Lichii's TextCheatParser accepts the file and that the combined enabled opcode count stays
/// within DmntCheatVm::MaximumProgramOpcodeCount.
[[nodiscard]] InstallResult InstallSelectedCheats(
    const std::filesystem::path& load_root, std::string_view title_id, std::string_view build_id,
    std::string_view pack_name, std::span<const CheatItem> selected_cheats,
    std::span<const std::string> disabled_addons = {}, u64 parent_title_id = 0);

} // namespace FrontendCommon::CheatDb
