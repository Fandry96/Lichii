// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Common {

struct ModSet {
    std::string name;
    std::vector<std::string> disabled_addons;
    std::vector<std::string> known_addons;

    bool operator==(const ModSet&) const = default;
};

[[nodiscard]] inline std::string TrimModSetName(std::string_view name) {
    const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
    std::size_t begin = 0;
    while (begin < name.size() && is_space(static_cast<unsigned char>(name[begin]))) {
        ++begin;
    }
    std::size_t end = name.size();
    while (end > begin && is_space(static_cast<unsigned char>(name[end - 1]))) {
        --end;
    }
    return std::string{name.substr(begin, end - begin)};
}

[[nodiscard]] inline bool ModSetNamesEqual(std::string_view lhs, std::string_view rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        const auto a = static_cast<unsigned char>(lhs[i]);
        const auto b = static_cast<unsigned char>(rhs[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::vector<std::string> NormalizeDisabledAddons(
    std::vector<std::string> disabled) {
    std::sort(disabled.begin(), disabled.end());
    disabled.erase(std::unique(disabled.begin(), disabled.end()), disabled.end());
    return disabled;
}

[[nodiscard]] inline std::optional<std::size_t> FindModSetByName(std::span<const ModSet> sets,
                                                                 std::string_view name) {
    const std::string trimmed = TrimModSetName(name);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < sets.size(); ++i) {
        if (ModSetNamesEqual(sets[i].name, trimmed)) {
            return i;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<std::size_t> FindMatchingModSet(
    std::span<const ModSet> sets, std::span<const std::string> current_disabled) {
    const std::vector<std::string> normalized = NormalizeDisabledAddons(
        std::vector<std::string>{current_disabled.begin(), current_disabled.end()});
    for (std::size_t i = 0; i < sets.size(); ++i) {
        if (NormalizeDisabledAddons(sets[i].disabled_addons) == normalized) {
            return i;
        }
    }
    return std::nullopt;
}

inline bool UpsertModSet(std::vector<ModSet>& sets, std::string_view raw_name,
                         std::vector<std::string> disabled_addons,
                         std::vector<std::string> known_addons = {}) {
    std::string name = TrimModSetName(raw_name);
    if (name.empty()) {
        return false;
    }
    auto normalized = NormalizeDisabledAddons(std::move(disabled_addons));
    auto normalized_known = NormalizeDisabledAddons(std::move(known_addons));
    if (const auto existing = FindModSetByName(sets, name)) {
        sets[*existing].name = std::move(name);
        sets[*existing].disabled_addons = std::move(normalized);
        sets[*existing].known_addons = std::move(normalized_known);
        return true;
    }
    sets.push_back(ModSet{
        .name = std::move(name),
        .disabled_addons = std::move(normalized),
        .known_addons = std::move(normalized_known),
    });
    return true;
}

inline bool RenameModSet(std::vector<ModSet>& sets, std::string_view old_name,
                         std::string_view new_raw_name) {
    const auto index = FindModSetByName(sets, old_name);
    if (!index) {
        return false;
    }
    std::string new_name = TrimModSetName(new_raw_name);
    if (new_name.empty()) {
        return false;
    }
    if (const auto collision = FindModSetByName(sets, new_name);
        collision && *collision != *index) {
        return false;
    }
    sets[*index].name = std::move(new_name);
    return true;
}

inline bool DeleteModSet(std::vector<ModSet>& sets, std::string_view name) {
    const auto index = FindModSetByName(sets, name);
    if (!index) {
        return false;
    }
    sets.erase(sets.begin() + static_cast<std::ptrdiff_t>(*index));
    return true;
}

[[nodiscard]] inline std::string EncodeModSetConfigName(std::string_view name) {
    static constexpr char Hex[] = "0123456789ABCDEF";
    // INI parsers trim unquoted values, so edge whitespace is escaped to survive a reload.
    const auto is_edge_space = [](char ch) {
        return std::isspace(static_cast<unsigned char>(ch)) != 0;
    };
    std::size_t first = 0;
    while (first < name.size() && is_edge_space(name[first])) {
        ++first;
    }
    std::size_t last = name.size();
    while (last > first && is_edge_space(name[last - 1])) {
        --last;
    }
    std::string out;
    out.reserve(name.size());
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char ch = name[i];
        const auto byte = static_cast<unsigned char>(ch);
        const bool edge_space = (i < first || i >= last) && is_edge_space(ch);
        if (edge_space || ch == '%' || ch == '\\' || ch == '/' || ch == '"' || ch == '\r' ||
            ch == '\n') {
            out.push_back('%');
            out.push_back(Hex[(byte >> 4) & 0xFU]);
            out.push_back(Hex[byte & 0xFU]);
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] inline std::string DecodeModSetConfigName(std::string_view encoded) {
    const auto hex_val = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'A' && ch <= 'F') {
            return 10 + (ch - 'A');
        }
        if (ch >= 'a' && ch <= 'f') {
            return 10 + (ch - 'a');
        }
        return -1;
    };
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '%' && i + 2 < encoded.size()) {
            const int hi = hex_val(encoded[i + 1]);
            const int lo = hex_val(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(encoded[i]);
    }
    return out;
}

[[nodiscard]] inline bool IsUpdateAddonKey(std::string_view key) {
    return key == "Update" || key == "Update (NAND)" || key == "Update (SDMC)" ||
           key.starts_with("Update@");
}

[[nodiscard]] inline bool IsHiddenUpdateAddonKey(std::string_view key) {
    return IsUpdateAddonKey(key);
}

[[nodiscard]] inline bool ModSetKnowsAnyUpdate(const ModSet& set) {
    return std::any_of(set.known_addons.begin(), set.known_addons.end(), IsUpdateAddonKey) ||
           std::any_of(set.disabled_addons.begin(), set.disabled_addons.end(), IsUpdateAddonKey);
}

[[nodiscard]] inline std::vector<std::string> FilterDisabledAddonsForKeys(
    std::span<const std::string> disabled_addons, std::span<const std::string> known_keys) {
    std::vector<std::string> filtered;
    for (const auto& entry : disabled_addons) {
        if (std::find(known_keys.begin(), known_keys.end(), entry) != known_keys.end()) {
            filtered.push_back(entry);
        }
    }
    return NormalizeDisabledAddons(std::move(filtered));
}

[[nodiscard]] inline std::vector<std::string> EffectiveDisabledAddonsForKeys(
    const ModSet& set, std::span<const std::string> known_keys) {
    std::vector<std::string> effective =
        FilterDisabledAddonsForKeys(set.disabled_addons, known_keys);
    if (!set.known_addons.empty()) {
        const bool knows_update = ModSetKnowsAnyUpdate(set);
        for (const auto& key : known_keys) {
            if (!key.starts_with('+') && (knows_update || !IsUpdateAddonKey(key)) &&
                std::find(set.known_addons.begin(), set.known_addons.end(), key) ==
                    set.known_addons.end()) {
                effective.push_back(key);
            }
        }
        effective = NormalizeDisabledAddons(std::move(effective));
    }
    return effective;
}

[[nodiscard]] inline std::optional<std::size_t> FindMatchingModSetForKeys(
    std::span<const ModSet> sets, std::span<const std::string> current_disabled,
    std::span<const std::string> known_keys) {
    const std::vector<std::string> normalized = NormalizeDisabledAddons(
        std::vector<std::string>{current_disabled.begin(), current_disabled.end()});
    std::vector<std::string> normalized_non_update;
    normalized_non_update.reserve(normalized.size());
    for (const auto& key : normalized) {
        if (!IsUpdateAddonKey(key)) {
            normalized_non_update.push_back(key);
        }
    }
    for (std::size_t i = 0; i < sets.size(); ++i) {
        const bool preserve_updates =
            !sets[i].known_addons.empty() && !ModSetKnowsAnyUpdate(sets[i]);
        const auto& target = preserve_updates ? normalized_non_update : normalized;
        if (EffectiveDisabledAddonsForKeys(sets[i], known_keys) == target) {
            return i;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline bool IsAddonEnabledInSet(std::span<const std::string> set_disabled,
                                              std::string_view addon_key,
                                              bool off_by_default = false,
                                              std::string_view enabled_addon_key = {}) {
    if (off_by_default) {
        return !enabled_addon_key.empty() &&
               std::find(set_disabled.begin(), set_disabled.end(), enabled_addon_key) !=
                   set_disabled.end();
    }
    return std::find(set_disabled.begin(), set_disabled.end(), addon_key) == set_disabled.end();
}

[[nodiscard]] inline bool IsAddonEnabledInSet(const ModSet& set, std::string_view addon_key,
                                              bool off_by_default = false,
                                              std::string_view enabled_addon_key = {}) {
    if (!set.known_addons.empty() &&
        std::find(set.known_addons.begin(), set.known_addons.end(), addon_key) ==
            set.known_addons.end()) {
        return false;
    }
    return IsAddonEnabledInSet(set.disabled_addons, addon_key, off_by_default, enabled_addon_key);
}

struct ModSetAddon {
    std::string key;
    bool enabled{false};
    bool is_update{false};
    bool off_by_default{false};
    std::string enabled_key{};
};

[[nodiscard]] inline bool IsUpdateAddon(const ModSetAddon& addon) {
    return addon.is_update || IsUpdateAddonKey(addon.key);
}

[[nodiscard]] inline bool ModSetKnowsAnyUpdate(const ModSet& set,
                                               std::span<const ModSetAddon> addons) {
    if (ModSetKnowsAnyUpdate(set)) {
        return true;
    }
    for (const auto& addon : addons) {
        if (addon.is_update &&
            (std::find(set.known_addons.begin(), set.known_addons.end(), addon.key) !=
                 set.known_addons.end() ||
             std::find(set.disabled_addons.begin(), set.disabled_addons.end(), addon.key) !=
                 set.disabled_addons.end())) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline std::vector<std::string> CollectKnownAddons(
    std::span<const ModSetAddon> addons) {
    std::vector<std::string> keys;
    keys.reserve(addons.size());
    for (const auto& addon : addons) {
        keys.push_back(addon.key);
    }
    return NormalizeDisabledAddons(std::move(keys));
}

[[nodiscard]] inline std::vector<std::string> CollectKnownStoredAddonKeys(
    std::span<const ModSetAddon> addons) {
    std::vector<std::string> keys;
    keys.reserve(addons.size() * 2);
    for (const auto& addon : addons) {
        keys.push_back(addon.key);
        if (addon.off_by_default && !addon.enabled_key.empty()) {
            keys.push_back(addon.enabled_key);
        }
    }
    return NormalizeDisabledAddons(std::move(keys));
}

[[nodiscard]] inline std::vector<std::string> ComputeStoredDisabledAddons(
    std::span<const ModSetAddon> addons) {
    std::vector<std::string> stored;
    for (const auto& addon : addons) {
        if (addon.off_by_default) {
            if (addon.enabled && !addon.enabled_key.empty()) {
                stored.push_back(addon.enabled_key);
            }
        } else if (!addon.enabled) {
            stored.push_back(addon.key);
        }
    }
    return NormalizeDisabledAddons(std::move(stored));
}

inline bool CaptureModSet(std::vector<ModSet>& sets, std::string_view raw_name,
                          std::span<const ModSetAddon> addons) {
    return UpsertModSet(sets, raw_name, ComputeStoredDisabledAddons(addons),
                        CollectKnownAddons(addons));
}

[[nodiscard]] inline std::vector<bool> ResolveModSetAddonStates(
    std::span<const ModSetAddon> addons, const ModSet& set) {
    const bool preserve_current_updates =
        !set.known_addons.empty() && !ModSetKnowsAnyUpdate(set, addons);
    std::vector<bool> states;
    states.reserve(addons.size());
    bool has_enabled_update = false;
    for (const auto& addon : addons) {
        const bool is_update = IsUpdateAddon(addon);
        bool should_enable =
            (is_update && preserve_current_updates)
                ? addon.enabled
                : IsAddonEnabledInSet(set, addon.key, addon.off_by_default, addon.enabled_key);
        if (is_update && should_enable) {
            if (has_enabled_update) {
                should_enable = false;
            } else {
                has_enabled_update = true;
            }
        }
        states.push_back(should_enable);
    }
    return states;
}

[[nodiscard]] inline std::vector<bool> ResolveModSetAddonStates(
    std::span<const ModSetAddon> addons, std::span<const std::string> set_disabled) {
    std::vector<bool> states;
    states.reserve(addons.size());
    bool has_enabled_update = false;
    for (const auto& addon : addons) {
        const bool is_update = IsUpdateAddon(addon);
        bool should_enable =
            IsAddonEnabledInSet(set_disabled, addon.key, addon.off_by_default, addon.enabled_key);
        if (is_update && should_enable) {
            if (has_enabled_update) {
                should_enable = false;
            } else {
                has_enabled_update = true;
            }
        }
        states.push_back(should_enable);
    }
    return states;
}

[[nodiscard]] inline bool DoesModSetMatchAddons(const ModSet& set,
                                                std::span<const ModSetAddon> addons) {
    const bool preserve_current_updates =
        !set.known_addons.empty() && !ModSetKnowsAnyUpdate(set, addons);
    bool has_enabled_update = false;
    for (const auto& addon : addons) {
        const bool is_update = IsUpdateAddon(addon);
        if (is_update && preserve_current_updates) {
            if (addon.enabled) {
                if (has_enabled_update) {
                    return false;
                }
                has_enabled_update = true;
            }
            continue;
        }
        if (addon.enabled !=
            IsAddonEnabledInSet(set, addon.key, addon.off_by_default, addon.enabled_key)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::optional<std::size_t> ResolveActiveModSet(
    std::span<const ModSet> sets, std::span<const ModSetAddon> addons,
    std::string_view preferred_name = {}) {
    if (const auto preferred = FindModSetByName(sets, preferred_name);
        preferred && DoesModSetMatchAddons(sets[*preferred], addons)) {
        return preferred;
    }
    for (std::size_t i = 0; i < sets.size(); ++i) {
        if (DoesModSetMatchAddons(sets[i], addons)) {
            return i;
        }
    }
    return std::nullopt;
}

[[nodiscard]] inline std::vector<std::string> MergeAppliedDisabledAddons(
    std::span<const ModSetAddon> addons, std::span<const std::string> previous_disabled,
    bool show_installed_updates,
    std::span<const std::uint32_t> container_update_versions = {}) {
    std::vector<std::string> disabled = ComputeStoredDisabledAddons(addons);
    if (!show_installed_updates && !previous_disabled.empty()) {
        // Checkable container update rows own their Update@<version> keys, and a stored Update
        // once one of them is switched back on.
        const auto own = [container_update_versions](std::string_view key) {
            return std::ranges::any_of(container_update_versions, [key](std::uint32_t version) {
                return key == std::string{"Update@"} + std::to_string(version);
            });
        };
        const bool keep_update =
            container_update_versions.empty() ||
            (std::ranges::find(previous_disabled, "Update") != previous_disabled.end() &&
             std::ranges::count_if(disabled, own) == std::ssize(container_update_versions));
        if (keep_update) {
            std::erase_if(disabled, own);
        }
        std::ranges::copy_if(previous_disabled, std::back_inserter(disabled),
                             [&](std::string_view key) {
                                 if (key == "Update (NAND)" || key == "Update (SDMC)") {
                                     return true;
                                 }
                                 if (keep_update) {
                                     return key == "Update" || key.starts_with("Update@");
                                 }
                                 return key.starts_with("Update@") && !own(key);
                             });
    }
    return NormalizeDisabledAddons(std::move(disabled));
}

} // namespace Common
