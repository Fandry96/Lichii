// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/shader_float16_policy.h"

namespace {

using Settings::ShaderFloat16Mode;
using Vulkan::AllowFloat16EnvState;
using Vulkan::InspectAllowFloat16Env;
using Vulkan::ParseAllowFloat16Env;
using Vulkan::ResolveShaderFloat16;

TEST_CASE("shaderFloat16 environment variable parser handles valid and invalid values",
          "[video_core][shader_float16]") {
    CHECK(InspectAllowFloat16Env(nullptr).state == AllowFloat16EnvState::Unset);
    CHECK(InspectAllowFloat16Env("").state == AllowFloat16EnvState::Unset);
    CHECK(InspectAllowFloat16Env("   \t ").state == AllowFloat16EnvState::Unset);
    CHECK_FALSE(ParseAllowFloat16Env(nullptr).has_value());
    CHECK_FALSE(ParseAllowFloat16Env("").has_value());

    CHECK(ParseAllowFloat16Env("1") == std::optional{true});
    CHECK(ParseAllowFloat16Env(" true ") == std::optional{true});
    CHECK(ParseAllowFloat16Env("ON") == std::optional{true});
    CHECK(ParseAllowFloat16Env("Yes") == std::optional{true});

    CHECK(ParseAllowFloat16Env("0") == std::optional{false});
    CHECK(ParseAllowFloat16Env("FALSE") == std::optional{false});
    CHECK(ParseAllowFloat16Env(" off ") == std::optional{false});
    CHECK(ParseAllowFloat16Env("no") == std::optional{false});

    const auto invalid = InspectAllowFloat16Env("maybe");
    CHECK(invalid.state == AllowFloat16EnvState::Invalid);
    CHECK(invalid.raw == "maybe");
    CHECK_FALSE(ParseAllowFloat16Env("2").has_value());
}

TEST_CASE("shaderFloat16 policy resolves Auto, On, Off, and env overrides",
          "[video_core][shader_float16]") {
    // Hardware lacking shaderFloat16 never enables guest or host float16.
    const auto no_hw = ResolveShaderFloat16({
        .hw_float16 = false,
        .amd_driver_workaround = true,
        .mode = ShaderFloat16Mode::On,
        .env_allow = true,
    });
    CHECK_FALSE(no_hw.guest_float16);
    CHECK_FALSE(no_hw.host_float16);
    CHECK_FALSE(no_hw.workaround_bypassed);
    CHECK_FALSE(no_hw.disabled_by_override);

    // Clean GPU keeps float16 in Auto and On, and disables it in Off.
    const auto clean_auto = ResolveShaderFloat16({.hw_float16 = true, .mode = ShaderFloat16Mode::Auto});
    CHECK(clean_auto.guest_float16);
    CHECK(clean_auto.host_float16);
    CHECK_FALSE(clean_auto.workaround_bypassed);
    CHECK_FALSE(clean_auto.disabled_by_override);

    const auto clean_off = ResolveShaderFloat16({.hw_float16 = true, .mode = ShaderFloat16Mode::Off});
    CHECK_FALSE(clean_off.guest_float16);
    CHECK_FALSE(clean_off.host_float16);
    CHECK_FALSE(clean_off.workaround_bypassed);
    CHECK(clean_off.disabled_by_override);

    // AMD / Intel Windows workarounds turn off both guest and host float16 in Auto, and enable in On.
    const auto amd_auto = ResolveShaderFloat16({
        .hw_float16 = true,
        .amd_driver_workaround = true,
        .mode = ShaderFloat16Mode::Auto,
    });
    CHECK_FALSE(amd_auto.guest_float16);
    CHECK_FALSE(amd_auto.host_float16);
    CHECK_FALSE(amd_auto.workaround_bypassed);

    const auto amd_on = ResolveShaderFloat16({
        .hw_float16 = true,
        .amd_driver_workaround = true,
        .mode = ShaderFloat16Mode::On,
    });
    CHECK(amd_on.guest_float16);
    CHECK(amd_on.host_float16);
    CHECK(amd_on.workaround_bypassed);
    CHECK_FALSE(amd_on.disabled_by_override);

    const auto intel_on = ResolveShaderFloat16({
        .hw_float16 = true,
        .intel_windows_workaround = true,
        .mode = ShaderFloat16Mode::On,
    });
    CHECK(intel_on.guest_float16);
    CHECK(intel_on.host_float16);
    CHECK(intel_on.workaround_bypassed);

    // NVIDIA Ampere+: Auto disables guest float16 while keeping host float16 active; On keeps both;
    // Off disables both.
    const auto ampere_auto = ResolveShaderFloat16({
        .hw_float16 = true,
        .nvidia_ampere_workaround = true,
        .mode = ShaderFloat16Mode::Auto,
    });
    CHECK_FALSE(ampere_auto.guest_float16);
    CHECK(ampere_auto.host_float16);
    CHECK_FALSE(ampere_auto.disabled_by_override);

    const auto ampere_on = ResolveShaderFloat16({
        .hw_float16 = true,
        .nvidia_ampere_workaround = true,
        .mode = ShaderFloat16Mode::On,
    });
    CHECK(ampere_on.guest_float16);
    CHECK(ampere_on.host_float16);
    CHECK(ampere_on.workaround_bypassed);

    const auto ampere_off = ResolveShaderFloat16({
        .hw_float16 = true,
        .nvidia_ampere_workaround = true,
        .mode = ShaderFloat16Mode::Off,
    });
    CHECK_FALSE(ampere_off.guest_float16);
    CHECK_FALSE(ampere_off.host_float16);
    CHECK(ampere_off.disabled_by_override);

    // Environment variable overrides setting in either direction.
    const auto env_wins_on = ResolveShaderFloat16({
        .hw_float16 = true,
        .amd_driver_workaround = true,
        .mode = ShaderFloat16Mode::Off,
        .env_allow = true,
    });
    CHECK(env_wins_on.guest_float16);
    CHECK(env_wins_on.host_float16);
    CHECK(env_wins_on.workaround_bypassed);
    CHECK_FALSE(env_wins_on.disabled_by_override);

    const auto env_wins_off = ResolveShaderFloat16({
        .hw_float16 = true,
        .nvidia_ampere_workaround = true,
        .mode = ShaderFloat16Mode::On,
        .env_allow = false,
    });
    CHECK_FALSE(env_wins_off.guest_float16);
    CHECK_FALSE(env_wins_off.host_float16);
    CHECK_FALSE(env_wins_off.workaround_bypassed);
    CHECK(env_wins_off.disabled_by_override);
}

} // namespace
