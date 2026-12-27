// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/room_mod_manifest.h"

namespace Common::RoomModManifest {

namespace {

inline constexpr std::string_view kHostRedirectModPrefix = "[Host redirect]";

[[nodiscard]] std::string ToLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

[[nodiscard]] std::size_t Utf8SequenceLength(unsigned char lead) noexcept {
    if ((lead & 0x80U) == 0) {
        return 1;
    }
    if ((lead & 0xE0U) == 0xC0U) {
        return 2;
    }
    if ((lead & 0xF0U) == 0xE0U) {
        return 3;
    }
    if ((lead & 0xF8U) == 0xF0U) {
        return 4;
    }
    return 0;
}

[[nodiscard]] bool IsValidUtf8Sequence(std::string_view raw, std::size_t pos,
                                       std::size_t seq_len) noexcept {
    if (seq_len == 0 || pos + seq_len > raw.size()) {
        return false;
    }
    if (seq_len == 1) {
        return true;
    }
    const auto b0 = static_cast<unsigned char>(raw[pos]);
    const auto b1 = static_cast<unsigned char>(raw[pos + 1]);
    for (std::size_t k = 1; k < seq_len; ++k) {
        if ((static_cast<unsigned char>(raw[pos + k]) & 0xC0U) != 0x80U) {
            return false;
        }
    }
    // Reject overlong encodings, UTF-16 surrogates, and codepoints above U+10FFFF.
    if (seq_len == 2 && b0 < 0xC2U) {
        return false;
    }
    if (seq_len == 3) {
        if ((b0 == 0xE0U && b1 < 0xA0U) || (b0 == 0xEDU && b1 >= 0xA0U)) {
            return false;
        }
    }
    if (seq_len == 4) {
        if ((b0 == 0xF0U && b1 < 0x90U) || (b0 == 0xF4U && b1 >= 0x90U) || b0 > 0xF4U) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string SanitizeOneModName(std::string_view raw) {
    if (raw.size() > kMaxRawModInputBytes) {
        raw = raw.substr(0, kMaxRawModInputBytes);
    }
    std::string cleaned;
    cleaned.reserve(std::min(raw.size(), kMaxModNameLength));
    bool prev_space = false;

    for (std::size_t i = 0; i < raw.size();) {
        const auto uch = static_cast<unsigned char>(raw[i]);
        const std::size_t seq_len = Utf8SequenceLength(uch);
        if (!IsValidUtf8Sequence(raw, i, seq_len)) {
            ++i;
            continue;
        }
        if (seq_len > 1) {
            if (cleaned.size() + seq_len > kMaxModNameLength) {
                break;
            }
            cleaned.append(raw.substr(i, seq_len));
            prev_space = false;
            i += seq_len;
            continue;
        }

        const char ch = raw[i++];
        if (uch < 0x20 || uch == 0x7F) {
            continue;
        }
        if (std::isspace(uch) != 0) {
            if (!cleaned.empty() && !prev_space) {
                if (cleaned.size() + 1 > kMaxModNameLength) {
                    break;
                }
                cleaned.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        if (cleaned.size() + 1 > kMaxModNameLength) {
            break;
        }
        cleaned.push_back(ch);
        prev_space = false;
    }

    while (!cleaned.empty() && cleaned.back() == ' ') {
        cleaned.pop_back();
    }
    return cleaned;
}

[[nodiscard]] bool HasModPayload(const std::filesystem::path& mod_dir) {
    std::error_code iter_ec;
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator it(mod_dir, iter_ec); !iter_ec && it != end;
         it.increment(iter_ec)) {
        std::error_code entry_ec;
        if (!it->is_directory(entry_ec)) {
            continue;
        }
        const std::string sub = ToLowerAscii(Common::FS::PathToUTF8String(it->path().filename()));
        if (sub == "romfs" || sub == "romfslite" || sub == "romfs_ext" || sub == "exefs" ||
            sub == "cheats" || sub == "manual_html") {
            std::error_code inner_ec;
            std::filesystem::directory_iterator inner(it->path(), inner_ec);
            if (!inner_ec && inner != end) {
                return true;
            }
        }
    }
    return false;
}

void CollectFromTitleDir(const std::filesystem::path& title_dir,
                         const std::unordered_set<std::string>& disabled_set,
                         bool online_service_redirect_enabled, std::vector<std::string>& active) {
    std::error_code ec;
    if (!std::filesystem::is_directory(title_dir, ec)) {
        return;
    }

    std::error_code iter_ec;
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator it(title_dir, iter_ec); !iter_ec && it != end;
         it.increment(iter_ec)) {
        const std::string name = Common::FS::PathToUTF8String(it->path().filename());
        if (disabled_set.contains(name)) {
            continue;
        }
        std::error_code entry_ec;
        if (it->is_directory(entry_ec)) {
            if (!online_service_redirect_enabled && name.starts_with(kHostRedirectModPrefix)) {
                continue;
            }
            if (!HasModPayload(it->path())) {
                continue;
            }
            active.push_back(name);
        } else if (it->is_regular_file(entry_ec) && name.starts_with("cheat_")) {
            active.push_back(name);
        }
    }
}

[[nodiscard]] bool HasSdmcModPayload(const std::filesystem::path& sdmc_title_dir,
                                     bool exefs_only = false) {
    std::error_code dir_ec;
    if (!std::filesystem::is_directory(sdmc_title_dir, dir_ec)) {
        return false;
    }
    std::error_code iter_ec;
    const std::filesystem::directory_iterator end;
    for (std::filesystem::directory_iterator it(sdmc_title_dir, iter_ec); !iter_ec && it != end;
         it.increment(iter_ec)) {
        std::error_code entry_ec;
        if (!it->is_directory(entry_ec)) {
            continue;
        }
        const std::string sub = ToLowerAscii(Common::FS::PathToUTF8String(it->path().filename()));
        const bool matches =
            exefs_only ? (sub == "exefs")
                       : (sub == "romfs" || sub == "romfslite" || sub == "romfs_ext" ||
                          sub == "exefs" || sub == "manual_html");
        if (matches) {
            std::error_code inner_ec;
            std::filesystem::directory_iterator inner(it->path(), inner_ec);
            if (!inner_ec && inner != end) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

std::vector<std::string> SanitizeModList(std::span<const std::string> raw_mods,
                                         bool* out_truncated, bool enforce_cap) {
    std::vector<std::string> sanitized;
    sanitized.reserve(raw_mods.size());
    std::unordered_set<std::string> seen;

    for (const auto& raw : raw_mods) {
        std::string name = SanitizeOneModName(raw);
        if (name.empty()) {
            continue;
        }
        std::string lower = ToLowerAscii(name);
        if (!seen.insert(std::move(lower)).second) {
            continue;
        }
        sanitized.push_back(std::move(name));
    }

    // Sort deterministically BEFORE bounding so filesystem enumeration order cannot drop
    // different mods on different peers when > kMaxRoomMods exist.
    std::ranges::sort(sanitized, [](const std::string& a, const std::string& b) {
        return ToLowerAscii(a) < ToLowerAscii(b);
    });
    const bool truncated = enforce_cap && sanitized.size() > kMaxRoomMods;
    if (out_truncated != nullptr) {
        *out_truncated = truncated;
    }
    if (truncated) {
        sanitized.resize(kMaxRoomMods);
    }
    return sanitized;
}

std::vector<std::string> CollectActiveGameMods(const std::filesystem::path& load_dir, u64 title_id,
                                               std::span<const std::string> disabled_addons,
                                               bool online_service_redirect_enabled,
                                               std::optional<u64> parent_title_id,
                                               bool* out_truncated,
                                               const std::filesystem::path& sdmc_load_dir,
                                               bool enforce_cap) {
    if (out_truncated != nullptr) {
        *out_truncated = false;
    }
    if (title_id == 0 || (load_dir.empty() && sdmc_load_dir.empty())) {
        return {};
    }

    std::unordered_set<std::string> disabled_set;
    disabled_set.reserve(disabled_addons.size());
    for (const auto& name : disabled_addons) {
        disabled_set.insert(name);
    }

    std::vector<std::string> active;
    if (!load_dir.empty()) {
        CollectFromTitleDir(load_dir / fmt::format("{:016X}", title_id), disabled_set,
                            online_service_redirect_enabled, active);
        if (parent_title_id && *parent_title_id != 0 && *parent_title_id != title_id) {
            CollectFromTitleDir(load_dir / fmt::format("{:016X}", *parent_title_id), disabled_set,
                                online_service_redirect_enabled, active);
        }
    }
    if (!sdmc_load_dir.empty()) {
        const bool sdmc_disabled = disabled_set.contains("SDMC");
        const auto is_valid_sdmc_id = [](u64 id) { return id != 0 && (id & 0xFFFU) != 0x800U; };
        // On current nx2, disabling "SDMC" skips LayeredFS (romfs/romfslite/romfs_ext/manual_html),
        // while PatchManager::PatchExeFS still applies SDMC exefs unless the effective SDMC root
        // directory name (<16-hex-title-id>) itself is in disabled_addons.
        std::string effective_root_name;
        std::error_code dir_ec;
        if (is_valid_sdmc_id(title_id)) {
            const auto candidate = fmt::format("{:016X}", title_id);
            if (std::filesystem::is_directory(sdmc_load_dir / candidate, dir_ec)) {
                effective_root_name = candidate;
            }
        }
        if (effective_root_name.empty() && parent_title_id && *parent_title_id != title_id &&
            is_valid_sdmc_id(*parent_title_id)) {
            const auto candidate = fmt::format("{:016X}", *parent_title_id);
            if (std::filesystem::is_directory(sdmc_load_dir / candidate, dir_ec)) {
                effective_root_name = candidate;
            }
        }
        const bool exefs_disabled =
            !effective_root_name.empty() && disabled_set.contains(effective_root_name);
        if (!sdmc_disabled || !exefs_disabled) {
            const auto has_sdmc = [&](u64 id) {
                return is_valid_sdmc_id(id) &&
                       HasSdmcModPayload(sdmc_load_dir / fmt::format("{:016X}", id), sdmc_disabled);
            };
            if (has_sdmc(title_id) ||
                (parent_title_id && *parent_title_id != title_id && has_sdmc(*parent_title_id))) {
                active.emplace_back("SDMC");
            }
        }
    }
    return SanitizeModList(active, out_truncated, enforce_cap);
}

CompatibilityDiff CompareMods(std::span<const std::string> room_mods,
                              std::span<const std::string> local_mods, bool room_truncated,
                              bool local_truncated, bool room_has_manifest) {
    CompatibilityDiff diff;
    bool room_overflow = false;
    const auto norm_room = SanitizeModList(room_mods, &room_overflow, true);
    const bool effective_room_truncated = room_truncated || room_overflow;
    const bool effective_has_manifest =
        room_has_manifest || effective_room_truncated || !norm_room.empty();

    if (!effective_has_manifest) {
        diff.status = CompatibilityStatus::NoModsAdvertised;
        return diff;
    }
    if (norm_room.empty() && effective_room_truncated) {
        diff.truncated = true;
        diff.status = CompatibilityStatus::Incomplete;
        return diff;
    }

    // Preserve complete local membership so local mods past kMaxRoomMods are never falsely
    // reported as missing.
    const auto norm_local = SanitizeModList(local_mods, nullptr, false);
    diff.truncated = effective_room_truncated || local_truncated;

    std::unordered_set<std::string> local_keys;
    local_keys.reserve(norm_local.size());
    for (const auto& mod : norm_local) {
        local_keys.insert(ToLowerAscii(mod));
    }

    std::unordered_set<std::string> room_keys;
    room_keys.reserve(norm_room.size());
    for (const auto& mod : norm_room) {
        const std::string key = ToLowerAscii(mod);
        room_keys.insert(key);
        if (local_keys.contains(key)) {
            diff.matched.push_back(mod);
        } else if (!local_truncated) {
            diff.missing.push_back(mod);
        }
    }

    if (!effective_room_truncated) {
        for (const auto& mod : norm_local) {
            if (!room_keys.contains(ToLowerAscii(mod))) {
                diff.extra.push_back(mod);
            }
        }
    }

    if (!diff.missing.empty() || !diff.extra.empty()) {
        diff.status = CompatibilityStatus::Mismatch;
    } else if (diff.truncated) {
        diff.status = CompatibilityStatus::Incomplete;
    } else {
        diff.status = CompatibilityStatus::Compatible;
    }
    return diff;
}

} // namespace Common::RoomModManifest
