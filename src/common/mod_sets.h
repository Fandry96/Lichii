// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cctype>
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
                         std::vector<std::string> disabled_addons) {
    std::string name = TrimModSetName(raw_name);
    if (name.empty()) {
        return false;
    }
    auto normalized = NormalizeDisabledAddons(std::move(disabled_addons));
    if (const auto existing = FindModSetByName(sets, name)) {
        sets[*existing].name = std::move(name);
        sets[*existing].disabled_addons = std::move(normalized);
        return true;
    }
    sets.push_back(ModSet{
        .name = std::move(name),
        .disabled_addons = std::move(normalized),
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

[[nodiscard]] inline bool IsAddonEnabledInSet(std::span<const std::string> set_disabled,
                                              std::string_view addon_key, bool off_by_default,
                                              std::string_view enabled_addon_key = {}) {
    if (off_by_default) {
        return std::find(set_disabled.begin(), set_disabled.end(), enabled_addon_key) !=
               set_disabled.end();
    }
    return std::find(set_disabled.begin(), set_disabled.end(), addon_key) == set_disabled.end();
}

} // namespace Common
