// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// Whether `VK_KHR_push_descriptor` should be disabled on this driver.
/// - Qualcomm proprietary 512.676.53 corrupts freed heap storage in
///   `vkCmdPushDescriptorSetWithTemplate` (#3638).
/// - Mesa ANV suffers a large performance loss when push descriptors are used (#3618).
constexpr bool ShouldDisablePushDescriptors(VkDriverId driver_id, u32 driver_version) noexcept {
    if (driver_id == VK_DRIVER_ID_QUALCOMM_PROPRIETARY &&
        driver_version == VK_MAKE_VERSION(512, 676, 53)) {
        return true;
    }
    if (driver_id == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA) {
        return true;
    }
    return false;
}

} // namespace Vulkan
