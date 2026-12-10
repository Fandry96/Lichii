// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string_view>

#include "common/cityhash.h"
#include "common/common_types.h"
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

    [[nodiscard]] constexpr std::optional<bool> AsOptional() const noexcept {
        switch (state) {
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
    return InspectAllowFloat16Env(raw_value).AsOptional();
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

struct PipelineFloat16PolicyInput {
    bool device_guest_float16{};
    bool device_host_float16{};
    bool nvidia_proprietary{};
    bool is_switch2{};
    Settings::ShaderFloat16Mode mode{Settings::ShaderFloat16Mode::Auto};
    std::optional<bool> env_allow{};
    bool env_nvidia_nx2_fp16{};
};

struct PipelineFloat16Decision {
    bool guest_float16{};
    bool enabled_by_nvidia_nx2_fp16{};
};

/// Resolves guest SPIR-V float16 translation for the pipeline cache, keeping explicit
/// `EDEN_NX2_ALLOW_FLOAT16` and `shader_float16_mode` overrides authoritative over the Switch-2
/// NVIDIA `EDEN_NX2_NVIDIA_FP16` opt-in under `Auto`.
[[nodiscard]] inline PipelineFloat16Decision ResolvePipelineGuestFloat16(
    const PipelineFloat16PolicyInput& input) {
    if (input.env_allow.has_value()) {
        if (!*input.env_allow) {
            return {};
        }
        return {.guest_float16 = input.device_guest_float16};
    }
    if (input.mode == Settings::ShaderFloat16Mode::Off) {
        return {};
    }
    if (input.mode == Settings::ShaderFloat16Mode::On) {
        return {.guest_float16 = input.device_guest_float16};
    }
    if (input.device_guest_float16) {
        return {.guest_float16 = true};
    }
    if (input.device_host_float16 && input.nvidia_proprietary && input.is_switch2 &&
        input.env_nvidia_nx2_fp16) {
        return {.guest_float16 = true, .enabled_by_nvidia_nx2_fp16 = true};
    }
    return {};
}

struct WarmVariantInput {
    u64 emission_stamp{};
    bool resolution_active{};
    u32 resolution_up_scale{};
    u32 resolution_down_shift{};
    bool disable_shader_loop_safety_checks{};
    bool fix_bloom_effects{};
    bool renderer_debug{};
    bool persisted{};
    bool float16_supported{};
};

/// Computes the precache marker variant hash from the emission stamp and effective pipeline
/// translation/build flags so `.warm` markers invalidate whenever effective float16 changes.
[[nodiscard]] inline u64 ComputeWarmVariant(const WarmVariantInput& input) {
    const std::array<u64, 9> inputs{
        input.emission_stamp,
        input.resolution_active ? 1ULL : 0ULL,
        input.resolution_up_scale,
        input.resolution_down_shift,
        input.disable_shader_loop_safety_checks ? 1ULL : 0ULL,
        input.fix_bloom_effects ? 1ULL : 0ULL,
        input.renderer_debug ? 1ULL : 0ULL,
        input.persisted ? 1ULL : 0ULL,
        input.float16_supported ? 1ULL : 0ULL,
    };
    return Common::CityHash64(reinterpret_cast<const char*>(inputs.data()), sizeof(inputs));
}

} // namespace Vulkan
