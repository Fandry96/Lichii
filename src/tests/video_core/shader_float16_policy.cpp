// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/push_descriptor_policy.h"
#include "video_core/vulkan_common/shader_float16_policy.h"

namespace {

using Settings::ShaderFloat16Mode;
using Vulkan::AllowFloat16EnvState;
using Vulkan::ComputePrecacheWarmVariant;
using Vulkan::InspectAllowFloat16Env;
using Vulkan::ParseAllowFloat16Env;
using Vulkan::PipelineFloat16Decision;
using Vulkan::PrecacheWarmVariantInput;
using Vulkan::ResolvePipelineGuestFloat16;
using Vulkan::ResolveShaderFloat16;

PipelineFloat16Decision ResolveNvidiaAmperePipeline(ShaderFloat16Mode mode,
                                                    std::optional<bool> env_allow,
                                                    bool env_nvidia_nx2_fp16,
                                                    bool is_switch2 = true,
                                                    bool nvidia_proprietary = true,
                                                    bool hw_float16 = true) {
    const auto device_decision = ResolveShaderFloat16({
        .hw_float16 = hw_float16,
        .nvidia_ampere_workaround = nvidia_proprietary,
        .amd_driver_workaround = !nvidia_proprietary,
        .mode = mode,
        .env_allow = env_allow,
    });
    return ResolvePipelineGuestFloat16({
        .device_guest_float16 = device_decision.guest_float16,
        .device_host_float16 = device_decision.host_float16,
        .nvidia_proprietary = nvidia_proprietary,
        .is_switch2 = is_switch2,
        .mode = mode,
        .env_allow = env_allow,
        .env_nvidia_nx2_fp16 = env_nvidia_nx2_fp16,
    });
}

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

    // Clean GPU keeps guest and host float16 in Auto and On, and disables only guest float16 in Off.
    const auto clean_auto = ResolveShaderFloat16({.hw_float16 = true, .mode = ShaderFloat16Mode::Auto});
    CHECK(clean_auto.guest_float16);
    CHECK(clean_auto.host_float16);
    CHECK_FALSE(clean_auto.workaround_bypassed);
    CHECK_FALSE(clean_auto.disabled_by_override);

    const auto clean_off = ResolveShaderFloat16({.hw_float16 = true, .mode = ShaderFloat16Mode::Off});
    CHECK_FALSE(clean_off.guest_float16);
    CHECK(clean_off.host_float16);
    CHECK_FALSE(clean_off.workaround_bypassed);
    CHECK(clean_off.disabled_by_override);

    // AMD / Intel Windows workarounds turn off both guest and host float16 in Auto and Off, and
    // enable both in On.
    const auto amd_auto = ResolveShaderFloat16({
        .hw_float16 = true,
        .amd_driver_workaround = true,
        .mode = ShaderFloat16Mode::Auto,
    });
    CHECK_FALSE(amd_auto.guest_float16);
    CHECK_FALSE(amd_auto.host_float16);
    CHECK_FALSE(amd_auto.workaround_bypassed);

    const auto amd_off = ResolveShaderFloat16({
        .hw_float16 = true,
        .amd_driver_workaround = true,
        .mode = ShaderFloat16Mode::Off,
    });
    CHECK_FALSE(amd_off.guest_float16);
    CHECK_FALSE(amd_off.host_float16);
    CHECK(amd_off.disabled_by_override);

    const auto intel_off = ResolveShaderFloat16({
        .hw_float16 = true,
        .intel_windows_workaround = true,
        .mode = ShaderFloat16Mode::Off,
    });
    CHECK_FALSE(intel_off.guest_float16);
    CHECK_FALSE(intel_off.host_float16);
    CHECK(intel_off.disabled_by_override);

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

    // NVIDIA Ampere+: Auto and Off disable guest float16 while keeping host float16 active; On keeps
    // both.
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
    CHECK(ampere_off.host_float16);
    CHECK(ampere_off.disabled_by_override);

    // Environment variable overrides setting in either direction for guest shaders while preserving
    // host workaround guards.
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
    CHECK(env_wins_off.host_float16);
    CHECK_FALSE(env_wins_off.workaround_bypassed);
    CHECK(env_wins_off.disabled_by_override);

    const auto amd_env_wins_off = ResolveShaderFloat16({
        .hw_float16 = true,
        .amd_driver_workaround = true,
        .mode = ShaderFloat16Mode::On,
        .env_allow = false,
    });
    CHECK_FALSE(amd_env_wins_off.guest_float16);
    CHECK_FALSE(amd_env_wins_off.host_float16);
    CHECK_FALSE(amd_env_wins_off.workaround_bypassed);
    CHECK(amd_env_wins_off.disabled_by_override);
}

TEST_CASE("EDEN_NX2_NVIDIA_FP16 interacts deterministically with shaderFloat16 overrides",
          "[video_core][shader_float16]") {
    // Under Auto with EDEN_NX2_ALLOW_FLOAT16 unset, Switch 2 on NVIDIA Ampere+ enables
    // guest_float16 only when EDEN_NX2_NVIDIA_FP16=1 is active.
    const auto nx2_auto_off =
        ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, std::nullopt, false);
    CHECK_FALSE(nx2_auto_off.guest_float16);
    CHECK_FALSE(nx2_auto_off.enabled_by_nvidia_nx2_fp16);

    const auto nx2_auto_on =
        ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, std::nullopt, true);
    CHECK(nx2_auto_on.guest_float16);
    CHECK(nx2_auto_on.enabled_by_nvidia_nx2_fp16);

    // Switch 1 titles and non-NVIDIA drivers never activate EDEN_NX2_NVIDIA_FP16 under Auto.
    const auto nx1_auto =
        ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, std::nullopt, true, false, true);
    CHECK_FALSE(nx1_auto.guest_float16);
    CHECK_FALSE(nx1_auto.enabled_by_nvidia_nx2_fp16);

    const auto non_nvidia_auto =
        ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, std::nullopt, true, true, false);
    CHECK_FALSE(non_nvidia_auto.guest_float16);
    CHECK_FALSE(non_nvidia_auto.enabled_by_nvidia_nx2_fp16);

    // Hardware without float16 remains disabled even if EDEN_NX2_NVIDIA_FP16=1.
    const auto no_hw =
        ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, std::nullopt, true, true, true, false);
    CHECK_FALSE(no_hw.guest_float16);
    CHECK_FALSE(no_hw.enabled_by_nvidia_nx2_fp16);

    // Explicit shader_float16_mode=Off blocks EDEN_NX2_NVIDIA_FP16=1.
    const auto mode_off = ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Off, std::nullopt, true);
    CHECK_FALSE(mode_off.guest_float16);
    CHECK_FALSE(mode_off.enabled_by_nvidia_nx2_fp16);

    // Explicit shader_float16_mode=On enables guest_float16 regardless of EDEN_NX2_NVIDIA_FP16.
    const auto mode_on = ResolveNvidiaAmperePipeline(ShaderFloat16Mode::On, std::nullopt, false);
    CHECK(mode_on.guest_float16);
    CHECK_FALSE(mode_on.enabled_by_nvidia_nx2_fp16);

    // Explicit EDEN_NX2_ALLOW_FLOAT16=0 blocks EDEN_NX2_NVIDIA_FP16=1 and shader_float16_mode=On.
    const auto allow_zero_auto = ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, false, true);
    CHECK_FALSE(allow_zero_auto.guest_float16);
    CHECK_FALSE(allow_zero_auto.enabled_by_nvidia_nx2_fp16);

    const auto allow_zero_on = ResolveNvidiaAmperePipeline(ShaderFloat16Mode::On, false, true);
    CHECK_FALSE(allow_zero_on.guest_float16);
    CHECK_FALSE(allow_zero_on.enabled_by_nvidia_nx2_fp16);

    // Explicit EDEN_NX2_ALLOW_FLOAT16=1 enables guest_float16 even with shader_float16_mode=Off.
    const auto allow_one_off = ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Off, true, false);
    CHECK(allow_one_off.guest_float16);
    CHECK_FALSE(allow_one_off.enabled_by_nvidia_nx2_fp16);

    // Defensive check: even if device_host_float16 is true, explicit Off or allow=0 blocks
    // guest_float16 directly at the pipeline policy layer.
    const auto direct_off = ResolvePipelineGuestFloat16({
        .device_guest_float16 = false,
        .device_host_float16 = true,
        .nvidia_proprietary = true,
        .is_switch2 = true,
        .mode = ShaderFloat16Mode::Off,
        .env_allow = std::nullopt,
        .env_nvidia_nx2_fp16 = true,
    });
    CHECK_FALSE(direct_off.guest_float16);

    const auto direct_allow_zero = ResolvePipelineGuestFloat16({
        .device_guest_float16 = true,
        .device_host_float16 = true,
        .nvidia_proprietary = true,
        .is_switch2 = true,
        .mode = ShaderFloat16Mode::On,
        .env_allow = false,
        .env_nvidia_nx2_fp16 = true,
    });
    CHECK_FALSE(direct_allow_zero.guest_float16);

    // Direct non-NVIDIA check with device_host_float16=true so nvidia_proprietary is tested
    // without short-circuiting on device_host_float16.
    const auto direct_non_nvidia = ResolvePipelineGuestFloat16({
        .device_guest_float16 = false,
        .device_host_float16 = true,
        .nvidia_proprietary = false,
        .is_switch2 = true,
        .env_nvidia_nx2_fp16 = true,
    });
    CHECK_FALSE(direct_non_nvidia.guest_float16);
    CHECK_FALSE(direct_non_nvidia.enabled_by_nvidia_nx2_fp16);
}

TEST_CASE("WarmVariant changes whenever effective float16 translation changes",
          "[video_core][shader_float16]") {
    const PrecacheWarmVariantInput base{
        .emission_stamp = 0x123456789ABCDEF0ULL,
        .resolution_active = true,
        .resolution_up_scale = 2,
        .resolution_down_shift = 0,
        .disable_shader_loop_safety_checks = false,
        .fix_bloom_effects = true,
        .renderer_debug = false,
        .persisted = true,
        .push_descriptor_supported = true,
        .descriptor_buffer_supported = false,
        .float16_supported = false,
    };

    const auto auto_off =
        ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, std::nullopt, false);
    const auto auto_nx2_fp16 =
        ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, std::nullopt, true);
    const auto mode_off = ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Off, std::nullopt, true);
    const auto allow_zero = ResolveNvidiaAmperePipeline(ShaderFloat16Mode::Auto, false, true);

    auto with_float16 = [&](bool float16_supported, bool persisted = true) {
        auto input = base;
        input.persisted = persisted;
        input.float16_supported = float16_supported;
        return ComputePrecacheWarmVariant(input);
    };

    CHECK(with_float16(auto_off.guest_float16) == with_float16(mode_off.guest_float16));
    CHECK(with_float16(auto_off.guest_float16) == with_float16(allow_zero.guest_float16));
    CHECK(with_float16(auto_nx2_fp16.guest_float16) != with_float16(auto_off.guest_float16));
    CHECK(with_float16(auto_nx2_fp16.guest_float16, false) !=
          with_float16(auto_off.guest_float16, false));

    // Verify float16_supported does not collide with push_descriptor or descriptor_buffer toggles.
    auto no_push = base;
    no_push.push_descriptor_supported = false;
    no_push.float16_supported = false;
    CHECK(ComputePrecacheWarmVariant(no_push) != with_float16(false));
    CHECK(ComputePrecacheWarmVariant(no_push) != with_float16(true));
}

} // namespace
