// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <filesystem>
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

[[nodiscard]] std::string ToLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

[[nodiscard]] std::string SanitizeOneModName(std::string_view raw) {
    std::string cleaned;
    cleaned.reserve(std::min(raw.size(), kMaxModNameLength));
    bool prev_space = false;

    for (const char ch : raw) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch < 0x20 || uch == 0x7F) {
            continue;
        }
        if (std::isspace(uch) != 0) {
            if (!cleaned.empty() && !prev_space) {
                cleaned.push_back(' ');
                prev_space = true;
            }
            continue;
        }
        cleaned.push_back(ch);
        prev_space = false;
        if (cleaned.size() >= kMaxModNameLength) {
            break;
        }
    }

    while (!cleaned.empty() && cleaned.back() == ' ') {
        cleaned.pop_back();
    }
    return cleaned;
}

[[nodiscard]] bool HasModPayload(const std::filesystem::path& mod_dir) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(mod_dir, ec)) {
        if (ec) {
            return false;
        }
        if (entry.is_directory(ec)) {
            const std::string sub = ToLowerAscii(Common::FS::PathToUTF8String(entry.path().filename()));
            if (sub == "romfs" || sub == "exefs" || sub == "cheats") {
                std::error_code inner_ec;
                auto it = std::filesystem::directory_iterator(entry.path(), inner_ec);
                if (!inner_ec && it != std::filesystem::directory_iterator{}) {
                    return true;
                }
            }
        }
    }
    return false;
}

} // namespace

std::vector<std::string> SanitizeModList(std::span<const std::string> raw_mods) {
    std::vector<std::string> sanitized;
    sanitized.reserve(std::min(raw_mods.size(), kMaxRoomMods));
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
        if (sanitized.size() >= kMaxRoomMods) {
            break;
        }
    }

    std::ranges::sort(sanitized, [](const std::string& a, const std::string& b) {
        return ToLowerAscii(a) < ToLowerAscii(b);
    });
    return sanitized;
}

std::vector<std::string> CollectActiveGameMods(const std::filesystem::path& load_dir, u64 title_id,
                                               std::span<const std::string> disabled_addons) {
    if (load_dir.empty() || title_id == 0) {
        return {};
    }

    const std::filesystem::path title_dir = load_dir / fmt::format("{:016X}", title_id);
    std::error_code ec;
    if (!std::filesystem::is_directory(title_dir, ec)) {
        return {};
    }

    std::unordered_set<std::string> disabled_set;
    disabled_set.reserve(disabled_addons.size());
    for (const auto& name : disabled_addons) {
        disabled_set.insert(name);
    }

    std::vector<std::string> active;
    for (const auto& entry : std::filesystem::directory_iterator(title_dir, ec)) {
        if (ec) {
            break;
        }
        if (!entry.is_directory(ec)) {
            continue;
        }
        const std::string name = Common::FS::PathToUTF8String(entry.path().filename());
        if (disabled_set.contains(name)) {
            continue;
        }
        if (!HasModPayload(entry.path())) {
            continue;
        }
        active.push_back(name);
    }
    return SanitizeModList(active);
}

CompatibilityDiff CompareMods(std::span<const std::string> room_mods,
                              std::span<const std::string> local_mods) {
    CompatibilityDiff diff;
    const auto norm_room = SanitizeModList(room_mods);
    if (norm_room.empty()) {
        diff.status = CompatibilityStatus::NoModsAdvertised;
        return diff;
    }

    const auto norm_local = SanitizeModList(local_mods);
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
        } else {
            diff.missing.push_back(mod);
        }
    }

    for (const auto& mod : norm_local) {
        if (!room_keys.contains(ToLowerAscii(mod))) {
            diff.extra.push_back(mod);
        }
    }

    diff.status = (diff.missing.empty() && diff.extra.empty()) ? CompatibilityStatus::Compatible
                                                               : CompatibilityStatus::Mismatch;
    return diff;
}

} // namespace Common::RoomModManifest
