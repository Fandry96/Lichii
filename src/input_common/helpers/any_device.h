// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/input.h"
#include "common/param_package.h"
#include "input_common/main.h"

namespace InputCommon {

struct CachedAnyController {
    std::string identity_key;
    Common::ParamPackage device_param;
    ButtonMapping buttons;
    AnalogMapping analogs;
    MotionMapping motions;
};

struct AnyDeviceProvider {
    using RefreshCallback = std::function<void()>;
    using Snapshot = std::vector<CachedAnyController>;

    struct RefreshSubscription {
        explicit RefreshSubscription(RefreshCallback callback_)
            : callback{std::move(callback_)} {}

        /// Cancels future deliveries and waits for any in-flight invocation to complete
        /// before the subscriber's state is destroyed.
        void Cancel() {
            std::scoped_lock lock{call_mutex};
            active = false;
            callback = {};
        }

        void Invoke() {
            std::scoped_lock lock{call_mutex};
            if (active && callback) {
                callback();
            }
        }

    private:
        std::mutex call_mutex;
        bool active{true};
        RefreshCallback callback;
    };

    mutable std::shared_mutex mutex;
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
            snapshot = std::make_shared<const Snapshot>();
        }
        {
            std::scoped_lock enum_lock{enumerate_mutex};
            cached_controllers.clear();
            cached_order.clear();
            has_initial_snapshot = false;
        }
        std::scoped_lock hook_lock{hooks_mutex};
        refresh_hooks.clear();
    }

    std::shared_ptr<const Snapshot> GetSnapshot() const {
        std::shared_lock lock{mutex};
        if (!alive || !snapshot) {
            static const auto empty = std::make_shared<const Snapshot>();
            return empty;
        }
        return snapshot;
    }

    std::shared_ptr<RefreshSubscription> RegisterRefreshHook(RefreshCallback callback) {
        auto handle = std::make_shared<RefreshSubscription>(std::move(callback));
        std::scoped_lock lock{hooks_mutex};
        refresh_hooks.emplace_back(handle);
        return handle;
    }

    /// Refreshes the cached controller snapshot from the main/event-pumping thread only.
    /// Existing controllers retain their cached analog/motion mappings so neither stick
    /// calibration nor SDL motion sensors are perturbed on periodic ticks.
    void NotifyRefresh(bool force = false) {
        const auto now = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock{hooks_mutex};
            if (!force && last_notify != std::chrono::steady_clock::time_point{} &&
                now - last_notify < std::chrono::milliseconds{250}) {
                return;
            }
            last_notify = now;
        }

        bool changed = false;
        {
            std::scoped_lock enum_lock{enumerate_mutex};
            std::shared_lock alive_lock{mutex};
            if (!alive || !get_devices || !is_controller) {
                return;
            }

            const auto devices = get_devices();
            std::vector<Common::ParamPackage> eligible_devices;
            eligible_devices.reserve(devices.size());

            for (const auto& device : devices) {
                if (!device.Has("engine")) {
                    continue;
                }
                const std::string engine = device.Get("engine", "");
                if (engine == "any" || engine == "mouse" || engine == "keyboard" ||
                    engine == "tas" || engine == "virtual_gamepad" ||
                    (engine == "android" && device.Get("port", 0) == 100) ||
                    !is_controller(device)) {
                    continue;
                }
                eligible_devices.push_back(device);
            }

            const auto build_constituent_key = [](const std::string& engine, int port,
                                                  const std::string& guid) {
                return engine + "|" + std::to_string(port) + "|" + guid;
            };

            // When a composite Dual controller (with guid2) is enumerated, suppress its
            // constituent standalone single-hand devices on the same (engine, port) so sideways
            // single-Joy-Con mappings and duplicate single-hand sources do not cross-talk.
            std::unordered_set<std::string> composite_constituents;
            for (const auto& device : eligible_devices) {
                if (!device.Has("guid2")) {
                    continue;
                }
                const std::string guid2 = device.Get("guid2", "");
                if (guid2.empty()) {
                    continue;
                }
                const std::string engine = device.Get("engine", "");
                const int port = device.Get("port", 0);
                const std::string guid1 = device.Get("guid", "");
                if (!guid1.empty()) {
                    composite_constituents.insert(build_constituent_key(engine, port, guid1));
                }
                composite_constituents.insert(build_constituent_key(engine, port, guid2));
            }

            std::vector<std::string> next_order;
            std::unordered_map<std::string, Common::ParamPackage> present;
            next_order.reserve(eligible_devices.size());

            for (const auto& device : eligible_devices) {
                const std::string guid2 =
                    device.Has("guid2") ? device.Get("guid2", "") : std::string{};
                if (guid2.empty()) {
                    const std::string guid = device.Get("guid", "");
                    if (!guid.empty() &&
                        composite_constituents.contains(build_constituent_key(
                            device.Get("engine", ""), device.Get("port", 0), guid))) {
                        continue;
                    }
                }
                const std::string id_key = BuildIdentityKey(device);
                if (present.emplace(id_key, device).second) {
                    next_order.push_back(id_key);
                }
            }

            if (next_order != cached_order) {
                changed = true;
            } else {
                for (const auto& id_key : next_order) {
                    if (!cached_controllers.contains(id_key)) {
                        changed = true;
                        break;
                    }
                }
            }

            if (!changed && has_initial_snapshot) {
                return;
            }

            std::unordered_map<std::string, CachedAnyController> next_cache;
            next_cache.reserve(next_order.size());
            auto next_snapshot = std::make_shared<Snapshot>();
            next_snapshot->reserve(next_order.size());

            for (const auto& id_key : next_order) {
                if (auto it = cached_controllers.find(id_key); it != cached_controllers.end()) {
                    next_snapshot->push_back(it->second);
                    next_cache.emplace(id_key, std::move(it->second));
                } else {
                    changed = true;
                    const auto& dev = present.at(id_key);
                    CachedAnyController entry{
                        .identity_key = id_key,
                        .device_param = dev,
                        .buttons = get_button_mapping ? get_button_mapping(dev) : ButtonMapping{},
                        .analogs = get_analog_mapping ? get_analog_mapping(dev) : AnalogMapping{},
                        .motions = get_motion_mapping ? get_motion_mapping(dev) : MotionMapping{},
                    };
                    next_snapshot->push_back(entry);
                    next_cache.emplace(id_key, std::move(entry));
                }
            }

            alive_lock.unlock();

            cached_controllers.swap(next_cache);
            cached_order.swap(next_order);
            has_initial_snapshot = true;
            {
                std::unique_lock write_lock{mutex};
                if (alive) {
                    snapshot = std::move(next_snapshot);
                }
            }
        }

        if (!changed) {
            return;
        }

        std::vector<std::shared_ptr<RefreshSubscription>> live_hooks;
        {
            std::scoped_lock lock{hooks_mutex};
            std::erase_if(refresh_hooks, [](const std::weak_ptr<RefreshSubscription>& weak) {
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
            hook->Invoke();
        }
    }

private:
    static std::string BuildIdentityKey(const Common::ParamPackage& device) {
        return device.Get("engine", "") + "|" + device.Get("guid", "") + "|" +
               device.Get("guid2", "") + "|" + std::to_string(device.Get("port", 0)) + "|" +
               std::to_string(device.Get("pad", 0));
    }

    std::mutex enumerate_mutex;
    bool has_initial_snapshot{false};
    std::vector<std::string> cached_order;
    std::unordered_map<std::string, CachedAnyController> cached_controllers;
    std::shared_ptr<const Snapshot> snapshot{std::make_shared<const Snapshot>()};

    std::mutex hooks_mutex;
    std::chrono::steady_clock::time_point last_notify{};
    std::vector<std::weak_ptr<RefreshSubscription>> refresh_hooks;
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
