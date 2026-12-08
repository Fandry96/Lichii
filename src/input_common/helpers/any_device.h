// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <shared_mutex>
#include <vector>

#include "common/input.h"
#include "common/param_package.h"
#include "input_common/main.h"

namespace InputCommon {

struct AnyDeviceProvider {
    std::shared_mutex mutex;
    bool alive{true};

    std::function<std::vector<Common::ParamPackage>()> get_devices;
    std::function<bool(const Common::ParamPackage&)> is_controller;
    std::function<ButtonMapping(const Common::ParamPackage&)> get_button_mapping;
    std::function<AnalogMapping(const Common::ParamPackage&)> get_analog_mapping;
    std::function<MotionMapping(const Common::ParamPackage&)> get_motion_mapping;

    void Invalidate() {
        std::unique_lock lock{mutex};
        alive = false;
    }
};

/**
 * Input device factory for engine "any": combines an optional fallback binding (e.g. keyboard)
 * with the default mappings of every connected controller, and refreshes automatically when
 * controllers are connected or disconnected.
 */
class AnyInputFactory final : public Common::Input::Factory<Common::Input::InputDevice> {
public:
    explicit AnyInputFactory(std::shared_ptr<AnyDeviceProvider> provider_);
    ~AnyInputFactory() override = default;

    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override;

private:
    std::shared_ptr<AnyDeviceProvider> provider;
};

/**
 * Output device factory for engine "any": forwards LED and vibration requests to connected
 * controllers.
 */
class AnyOutputFactory final : public Common::Input::Factory<Common::Input::OutputDevice> {
public:
    explicit AnyOutputFactory(std::shared_ptr<AnyDeviceProvider> provider_);
    ~AnyOutputFactory() override = default;

    std::unique_ptr<Common::Input::OutputDevice> Create(
        const Common::ParamPackage& params) override;

private:
    std::shared_ptr<AnyDeviceProvider> provider;
};

} // namespace InputCommon
