// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/param_package.h"

namespace Core::HID {

/// Maximum number of extra bindings stored alongside a button's primary binding
/// ("alt", "alt2", ..., "alt15"), for 16 total bindings with O(1) escaping depth.
inline constexpr std::size_t MaxExtraButtonBindings = 15;

/// Returns the 0-based extra binding slot (0 for "alt", 1 for "alt2", ..., 14 for "alt15")
/// when `key` is a canonical extra binding key. Rejects "alt0", "alt1", leading zeros, signs,
/// non-ASCII digits, and indices past MaxExtraButtonBindings.
[[nodiscard]] constexpr std::optional<std::size_t> ParseExtraButtonBindingIndex(
    std::string_view key) noexcept {
    if (key == "alt") {
        return 0;
    }
    if (!key.starts_with("alt") || key.size() <= 3) {
        return std::nullopt;
    }
    const std::string_view digits = key.substr(3);
    if (digits[0] < '1' || digits[0] > '9') {
        return std::nullopt;
    }
    std::size_t number = 0;
    for (const char ch : digits) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        number = number * 10 + static_cast<std::size_t>(ch - '0');
        if (number > MaxExtraButtonBindings) {
            return std::nullopt;
        }
    }
    if (number < 2) {
        return std::nullopt;
    }
    return number - 1;
}

/// Returns the serialized ParamPackage key for the given 0-based extra binding slot.
/// Slot 0 maps to "alt" (preserving #2615 compatibility); slot N maps to "alt<N+1>".
[[nodiscard]] inline std::string ExtraButtonBindingKey(std::size_t extra_index) {
    if (extra_index == 0) {
        return "alt";
    }
    return "alt" + std::to_string(extra_index + 1);
}

/// Removes all canonical extra binding keys ("alt", "alt2", ..., "alt15") from `params`.
inline void ClearExtraButtonBindings(Common::ParamPackage& params) {
    for (std::size_t i = 0; i < MaxExtraButtonBindings; ++i) {
        params.Erase(ExtraButtonBindingKey(i));
    }
}

/// Returns a copy of `params` containing only the primary binding (all extra keys removed).
[[nodiscard]] inline Common::ParamPackage StripExtraButtonBindings(
    const Common::ParamPackage& params) {
    Common::ParamPackage stripped = params;
    ClearExtraButtonBindings(stripped);
    return stripped;
}

namespace Detail {

inline bool IsSerializedEmpty(const std::string& raw) noexcept {
    return raw.empty() || raw == "[empty]";
}

inline void CollectExtraButtonBindings(const Common::ParamPackage& params,
                                       std::vector<Common::ParamPackage>& out,
                                       std::size_t remaining_depth) {
    if (remaining_depth == 0) {
        return;
    }
    for (std::size_t i = 0; i < MaxExtraButtonBindings && out.size() < MaxExtraButtonBindings;
         ++i) {
        const std::string raw = params.Get(ExtraButtonBindingKey(i), "");
        if (IsSerializedEmpty(raw)) {
            continue;
        }
        Common::ParamPackage nested{raw};
        Common::ParamPackage stripped = StripExtraButtonBindings(nested);
        if (!IsSerializedEmpty(stripped.Serialize())) {
            out.push_back(std::move(stripped));
        }
        // Safely flatten any legacy nested alt bindings stored inside an alt slot.
        CollectExtraButtonBindings(nested, out, remaining_depth - 1);
    }
}

} // namespace Detail

/// Returns all extra bindings in numeric order ("alt", "alt2", ...), skipping empty entries
/// and flattening any legacy nested "alt" bindings. Each returned ParamPackage is stripped.
[[nodiscard]] inline std::vector<Common::ParamPackage> GetExtraButtonBindings(
    const Common::ParamPackage& params) {
    std::vector<Common::ParamPackage> extras;
    Detail::CollectExtraButtonBindings(params, extras, MaxExtraButtonBindings);
    return extras;
}

/// Returns true if `params` contains at least one non-empty extra binding.
[[nodiscard]] inline bool HasExtraButtonBindings(const Common::ParamPackage& params) {
    return !GetExtraButtonBindings(params).empty();
}

/// Replaces all extra binding keys in `params` with a compacted copy of `extras` ("alt", "alt2",
/// ...), erasing any stale higher slots and capping at MaxExtraButtonBindings.
inline void SetExtraButtonBindings(Common::ParamPackage& params,
                                   std::span<const Common::ParamPackage> extras) {
    ClearExtraButtonBindings(params);
    std::size_t slot = 0;
    for (const auto& extra : extras) {
        if (slot >= MaxExtraButtonBindings) {
            break;
        }
        const Common::ParamPackage clean = StripExtraButtonBindings(extra);
        if (Detail::IsSerializedEmpty(clean.Serialize())) {
            continue;
        }
        params.Set(ExtraButtonBindingKey(slot), clean.Serialize());
        ++slot;
    }
}

/// Appends `extra` to `params`'s compacted extra binding list if below MaxExtraButtonBindings.
/// Returns false if the binding is empty or the cap has already been reached.
inline bool AppendExtraButtonBinding(Common::ParamPackage& params,
                                     const Common::ParamPackage& extra) {
    auto extras = GetExtraButtonBindings(params);
    if (extras.size() >= MaxExtraButtonBindings) {
        return false;
    }
    const Common::ParamPackage clean = StripExtraButtonBindings(extra);
    if (Detail::IsSerializedEmpty(clean.Serialize())) {
        return false;
    }
    extras.push_back(clean);
    SetExtraButtonBindings(params, extras);
    return true;
}

/// Removes the extra binding at 0-based `extra_index` and compacts remaining slots.
/// Returns false if `extra_index` is out of range.
inline bool RemoveExtraButtonBinding(Common::ParamPackage& params, std::size_t extra_index) {
    auto extras = GetExtraButtonBindings(params);
    if (extra_index >= extras.size()) {
        return false;
    }
    extras.erase(extras.begin() + static_cast<std::ptrdiff_t>(extra_index));
    SetExtraButtonBindings(params, extras);
    return true;
}

} // namespace Core::HID
