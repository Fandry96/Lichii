// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

#include "common/input.h"
#include "common/param_package.h"
#include "input_common/main.h"

namespace InputCommon {

struct AnyDeviceProvider {
    using RefreshCallback = std::function<void()>;

    std::shared_mutex mutex;
    bool alive{true};

    std::function<std::vector<Common::ParamPackage>()> get_devices;
    std::function<bool(const Common::ParamPackage&)> is_controller;
    std::function<ButtonMapping(const Common::ParamPackage&)> get_button_mapping;
    std::function<AnalogMapping(const Common::ParamPackage&)> get_analog_mapping;
    std::function<MotionMapping(const Common::ParamPackage&)> get_motion_mapping;

    void Invalidate() {
        {
            std::unique_lock lock{mutex};
            alive = false;
        }
        std::scoped_lock hook_lock{hooks_mutex};
        refresh_hooks.clear();
    }

    std::shared_ptr<RefreshCallback> RegisterRefreshHook(RefreshCallback callback) {
        auto handle = std::make_shared<RefreshCallback>(std::move(callback));
        std::scoped_lock lock{hooks_mutex};
        refresh_hooks.emplace_back(handle);
        return handle;
    }

    /// Invoked outside UpdateEngine locks (e.g. from InputSubsystem::PumpEvents) to refresh
    /// connected controllers on active Any devices.
    void NotifyRefresh(bool force = false) {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::shared_ptr<RefreshCallback>> live_hooks;
        {
            std::scoped_lock lock{hooks_mutex};
            if (!force && last_notify != std::chrono::steady_clock::time_point{} &&
                now - last_notify < std::chrono::milliseconds{250}) {
                return;
            }
            last_notify = now;
            std::erase_if(refresh_hooks, [](const std::weak_ptr<RefreshCallback>& weak) {
                return weak.expired();
            });
            live_hooks.reserve(refresh_hooks.size());
            for (const auto& weak : refresh_hooks) {
                if (auto locked = weak.lock()) {
                    live_hooks.push_back(std::move(locked));
                }
            }
        }
        for (const auto& hook : live_hooks) {
            if (*hook) {
                (*hook)();
            }
        }
    }

private:
    std::mutex hooks_mutex;
    std::chrono::steady_clock::time_point last_notify{};
    std::vector<std::weak_ptr<RefreshCallback>> refresh_hooks;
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
