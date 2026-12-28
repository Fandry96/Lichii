// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

#include "common/input.h"

namespace InputCommon {

/**
 * A motion device factory that takes four directional button devices and combines them into a
 * simulated accelerometer and gyroscope device.
 */
class MotionFromButton final : public Common::Input::Factory<Common::Input::InputDevice> {
public:
    static constexpr float DefaultTiltAngleDegrees = 45.0f;
    static constexpr float MinTiltAngleDegrees = 5.0f;
    static constexpr float MaxTiltAngleDegrees = 85.0f;

    static constexpr float DefaultTiltSpeedDegreesPerSec = 180.0f;
    static constexpr float MinTiltSpeedDegreesPerSec = 15.0f;
    static constexpr float MaxTiltSpeedDegreesPerSec = 720.0f;

    /**
     * Creates a motion device from directional button devices.
     * @param params contains parameters for creating the device:
     *     - "up": a serialized ParamPackage for tilting forward
     *     - "down": a serialized ParamPackage for tilting backward
     *     - "left": a serialized ParamPackage for tilting left
     *     - "right": a serialized ParamPackage for tilting right
     *     - "tilt_angle": float degrees in [5, 85], default 45
     *     - "tilt_speed": float degrees/sec in [15, 720], default 180
     */
    std::unique_ptr<Common::Input::InputDevice> Create(const Common::ParamPackage& params) override;
};

} // namespace InputCommon
