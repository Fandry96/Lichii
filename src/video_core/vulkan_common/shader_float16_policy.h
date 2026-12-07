// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string_view>

#include "common/settings_enums.h"

namespace Vulkan {

enum class AllowFloat16EnvState {
    Unset,
    ForceOn,
    ForceOff,
    Invalid,
};

struct AllowFloat16Env {
    AllowFloat16EnvState state{AllowFloat16EnvState::Unset};
    std::string_view raw{};
};

inline std::string_view TrimAsciiWhitespace(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    return value;
}

inline bool EqualsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs) {
    return lhs.size() == rhs.size() &&
           std::ranges::equal(lhs, rhs, [](unsigned char a, unsigned char b) {
               return std::tolower(a) == std::tolower(b);
           });
}

[[nodiscard]] inline AllowFloat16Env InspectAllowFloat16Env(const char* raw_value) {
    if (raw_value == nullptr) {
        return {};
    }
    const std::string_view trimmed = TrimAsciiWhitespace(raw_value);
    if (trimmed.empty()) {
        return {};
    }
    constexpr std::array<std::string_view, 4> Truthy{"1", "true", "on", "yes"};
    constexpr std::array<std::string_view, 4> Falsy{"0", "false", "off", "no"};
    for (const auto token : Truthy) {
        if (EqualsIgnoreCaseAscii(trimmed, token)) {
            return {AllowFloat16EnvState::ForceOn, trimmed};
        }
    }
    for (const auto token : Falsy) {
        if (EqualsIgnoreCaseAscii(trimmed, token)) {
            return {AllowFloat16EnvState::ForceOff, trimmed};
        }
    }
    return {AllowFloat16EnvState::Invalid, trimmed};
}

[[nodiscard]] inline std::optional<bool> ParseAllowFloat16Env(const char* raw_value) {
    switch (InspectAllowFloat16Env(raw_value).state) {
    case AllowFloat16EnvState::ForceOn:
        return true;
    case AllowFloat16EnvState::ForceOff:
        return false;
    case AllowFloat16EnvState::Unset:
    case AllowFloat16EnvState::Invalid:
        return std::nullopt;
    }
    return std::nullopt;
}

struct ShaderFloat16PolicyInput {
    bool hw_float16{};
    bool nvidia_ampere_workaround{};
    bool amd_driver_workaround{};
    bool intel_windows_workaround{};
    Settings::ShaderFloat16Mode mode{Settings::ShaderFloat16Mode::Auto};
    std::optional<bool> env_allow{};
};

struct ShaderFloat16Decision {
    bool guest_float16{};
    bool host_float16{};
    bool workaround_bypassed{};
    bool disabled_by_override{};
};

[[nodiscard]] inline ShaderFloat16Decision ResolveShaderFloat16(
    const ShaderFloat16PolicyInput& input) {
    if (!input.hw_float16) {
        return {};
    }
    const bool any_workaround = input.nvidia_ampere_workaround || input.amd_driver_workaround ||
                                input.intel_windows_workaround;

    bool guest_float16 = !any_workaround;
    bool workaround_bypassed = false;
    bool disabled_by_override = false;
    if (input.env_allow.has_value()) {
        guest_float16 = *input.env_allow;
        workaround_bypassed = guest_float16 && any_workaround;
        disabled_by_override = !guest_float16;
    } else if (input.mode == Settings::ShaderFloat16Mode::On) {
        guest_float16 = true;
        workaround_bypassed = any_workaround;
    } else if (input.mode == Settings::ShaderFloat16Mode::Off) {
        guest_float16 = false;
        disabled_by_override = true;
    }

    // Keep host-only float16 enabled for NVIDIA Ampere+ when guest float16 is disabled by Auto
    // workaround, matching existing host frame-generation behavior; explicit Off disables both.
    const bool host_float16 =
        guest_float16 ||
        (input.nvidia_ampere_workaround && !input.amd_driver_workaround &&
         !input.intel_windows_workaround && !disabled_by_override);
    return {
        .guest_float16 = guest_float16,
        .host_float16 = host_float16,
        .workaround_bypassed = workaround_bypassed,
        .disabled_by_override = disabled_by_override,
    };
}

} // namespace Vulkan
