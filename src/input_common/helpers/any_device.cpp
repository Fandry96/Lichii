// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/settings_input.h"
#include "input_common/helpers/any_device.h"

namespace InputCommon {

namespace {

constexpr auto RefreshInterval = std::chrono::milliseconds{250};

enum class AnyKind {
    Button,
    Stick,
    Motion,
};

bool IsSafeNonAnyParam(const Common::ParamPackage& param) {
    return param.Has("engine") && param.Get("engine", "") != "any";
}

float SanitizeAnalogForButton(const Common::Input::AnalogStatus& analog) {
    const auto& props = analog.properties;
    float value = std::isfinite(analog.raw_value) ? analog.raw_value : 0.0f;
    value += props.offset;

    const float abs_val = std::abs(value);
    if (abs_val <= props.deadzone || props.deadzone >= 1.0f || props.range == 0.0f) {
        return 0.0f;
    }

    const float deadzone_factor =
        (abs_val - props.deadzone) / (abs_val * (1.0f - props.deadzone));
    value = value * deadzone_factor / props.range;
    if (props.inverted) {
        value = -value;
    }
    return std::clamp(value, -1.0f, 1.0f);
}

bool CallbackToPressed(const Common::Input::CallbackStatus& callback) {
    bool pressed = false;
    switch (callback.type) {
    case Common::Input::InputType::Button:
        pressed = callback.button_status.value;
        if (callback.button_status.inverted) {
            pressed = !pressed;
        }
        return pressed;
    case Common::Input::InputType::Trigger:
        pressed = callback.trigger_status.pressed.value;
        if (callback.trigger_status.pressed.inverted) {
            pressed = !pressed;
        }
        return pressed;
    case Common::Input::InputType::Analog: {
        const float value = SanitizeAnalogForButton(callback.analog_status);
        pressed = value > callback.analog_status.properties.threshold;
        if (callback.analog_status.properties.inverted_button) {
            pressed = !pressed;
        }
        return pressed;
    }
    case Common::Input::InputType::Motion:
        return std::abs(callback.motion_status.gyro.x.raw_value) > 1.0f;
    default:
        return false;
    }
}

float StickActiveScore(const Common::Input::StickStatus& stick) {
    const float raw_x = std::isfinite(stick.x.raw_value) ? stick.x.raw_value : 0.0f;
    const float raw_y = std::isfinite(stick.y.raw_value) ? stick.y.raw_value : 0.0f;
    const float x = raw_x + stick.x.properties.offset;
    const float y = raw_y + stick.y.properties.offset;
    const float mag_sq = x * x + y * y;
    const float deadzone = (std::max)(stick.x.properties.deadzone, stick.y.properties.deadzone);
    if (mag_sq <= deadzone * deadzone) {
        return 0.0f;
    }
    return mag_sq;
}

std::vector<Common::ParamPackage> CollectControllerParams(const AnyDeviceProvider& provider,
                                                          AnyKind kind, int index) {
    std::vector<Common::ParamPackage> result;
    if (!provider.get_devices || !provider.is_controller) {
        return result;
    }

    const auto devices = provider.get_devices();
    for (const auto& device : devices) {
        if (!IsSafeNonAnyParam(device) || !provider.is_controller(device)) {
            continue;
        }
        switch (kind) {
        case AnyKind::Button: {
            if (!provider.get_button_mapping) {
                break;
            }
            const auto mapping = provider.get_button_mapping(device);
            const auto it = mapping.find(static_cast<Settings::NativeButton::Values>(index));
            if (it != mapping.end() && IsSafeNonAnyParam(it->second)) {
                result.push_back(it->second);
            }
            break;
        }
        case AnyKind::Stick: {
            if (!provider.get_analog_mapping) {
                break;
            }
            const auto mapping = provider.get_analog_mapping(device);
            const auto it = mapping.find(static_cast<Settings::NativeAnalog::Values>(index));
            if (it != mapping.end() && IsSafeNonAnyParam(it->second)) {
                result.push_back(it->second);
            }
            break;
        }
        case AnyKind::Motion: {
            if (!provider.get_motion_mapping) {
                break;
            }
            const auto mapping = provider.get_motion_mapping(device);
            const auto it = mapping.find(static_cast<Settings::NativeMotion::Values>(index));
            if (it != mapping.end() && IsSafeNonAnyParam(it->second)) {
                result.push_back(it->second);
            }
            break;
        }
        }
    }
    return result;
}

std::string BuildSignature(const std::vector<Common::ParamPackage>& params) {
    std::string sig;
    for (const auto& param : params) {
        sig += param.Serialize();
        sig.push_back('\n');
    }
    return sig;
}

class AnyInputDevice final : public Common::Input::InputDevice {
public:
    AnyInputDevice(std::shared_ptr<AnyDeviceProvider> provider_, AnyKind kind_, int index_,
                   std::string fallback_param_)
        : provider{std::move(provider_)}, kind{kind_}, index{index_},
          fallback_param{std::move(fallback_param_)} {
        RebuildSources();

        updater = Common::Input::CreateInputDevice(Common::ParamPackage{{"engine", "updater"}});
        if (updater) {
            updater->SetCallback({
                .on_change = [this](const Common::Input::CallbackStatus&) { MaybeRefresh(); },
            });
        }
    }

    ~AnyInputDevice() override {
        if (updater) {
            updater->SetCallback({});
            updater.reset();
        }
        std::vector<SourceEntry> old_sources;
        {
            std::scoped_lock lock{state_mutex};
            old_sources.swap(sources);
        }
        DetachAndDestroy(std::move(old_sources));
    }

    void ForceUpdate() override {
        RebuildSources();
        std::optional<Common::Input::CallbackStatus> status;
        {
            std::scoped_lock lock{state_mutex};
            if (kind == AnyKind::Button) {
                bool pressed = false;
                for (auto& entry : sources) {
                    if (entry.device) {
                        if (const auto live = entry.device->ReadButton(); live.has_value()) {
                            entry.pressed = live->inverted ? !live->value : live->value;
                        }
                    }
                    if (entry.pressed) {
                        pressed = true;
                    }
                }
                last_button_pressed = pressed;
                status = MakeButtonCallback(pressed);
            } else if (kind == AnyKind::Stick) {
                status = ComputeCombinedStickLocked();
            }
        }
        if (status) {
            TriggerOnChange(*status);
        }
    }

    std::optional<Common::Input::ButtonStatus> ReadButton() const override {
        if (kind != AnyKind::Button) {
            return std::nullopt;
        }
        std::scoped_lock lock{state_mutex};
        bool pressed = false;
        for (const auto& entry : sources) {
            if (entry.device) {
                if (const auto live = entry.device->ReadButton(); live.has_value()) {
                    const bool live_pressed = live->inverted ? !live->value : live->value;
                    if (live_pressed) {
                        pressed = true;
                        break;
                    }
                    continue;
                }
            }
            if (entry.pressed) {
                pressed = true;
                break;
            }
        }
        return Common::Input::ButtonStatus{.value = pressed};
    }

private:
    struct SourceEntry {
        std::unique_ptr<Common::Input::InputDevice> device;
        bool pressed{};
        Common::Input::StickStatus stick{};
        u64 update_seq{};
    };

    static void DetachAndDestroy(std::vector<SourceEntry> old_sources) {
        for (auto& entry : old_sources) {
            if (entry.device) {
                entry.device->SetCallback({});
            }
        }
        old_sources.clear();
    }

    static Common::Input::CallbackStatus MakeButtonCallback(bool pressed) {
        return Common::Input::CallbackStatus{
            .type = Common::Input::InputType::Button,
            .button_status = {.value = pressed},
        };
    }

    bool AnyButtonPressedLocked() const {
        return std::any_of(sources.begin(), sources.end(),
                           [](const SourceEntry& entry) { return entry.pressed; });
    }

    Common::Input::CallbackStatus ComputeCombinedStickLocked() const {
        Common::Input::StickStatus best{};
        float best_score = 0.0f;
        u64 best_seq = 0;
        bool found_active = false;

        for (const auto& entry : sources) {
            const float score = StickActiveScore(entry.stick);
            if (score > 0.0f) {
                if (!found_active || score > best_score ||
                    (score == best_score && entry.update_seq > best_seq)) {
                    found_active = true;
                    best_score = score;
                    best_seq = entry.update_seq;
                    best = entry.stick;
                }
            } else if (!found_active && entry.update_seq > best_seq) {
                best_seq = entry.update_seq;
                best = entry.stick;
            }
        }

        return Common::Input::CallbackStatus{
            .type = Common::Input::InputType::Stick,
            .stick_status = best,
        };
    }

    void MaybeRefresh() {
        const auto now = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock{refresh_mutex};
            if (now - last_refresh < RefreshInterval) {
                return;
            }
            last_refresh = now;
        }
        RebuildSources();
    }

    void RebuildSources() {
        std::vector<Common::ParamPackage> desired;
        if (!fallback_param.empty()) {
            Common::ParamPackage fallback{fallback_param};
            if (IsSafeNonAnyParam(fallback)) {
                desired.push_back(std::move(fallback));
            }
        }

        if (provider) {
            std::shared_lock provider_lock{provider->mutex};
            if (provider->alive) {
                auto controller_params = CollectControllerParams(*provider, kind, index);
                for (auto& param : controller_params) {
                    desired.push_back(std::move(param));
                }
            }
        }

        const std::string signature = BuildSignature(desired);
        {
            std::scoped_lock lock{state_mutex};
            if (initialized && signature == current_signature) {
                return;
            }
        }

        std::vector<SourceEntry> next_sources;
        next_sources.reserve(desired.size());
        for (const auto& param : desired) {
            auto dev = Common::Input::CreateInputDevice(param);
            if (!dev) {
                continue;
            }
            next_sources.push_back(SourceEntry{.device = std::move(dev)});
        }

        std::vector<SourceEntry> old_sources;
        std::optional<Common::Input::CallbackStatus> reset_status;
        {
            std::scoped_lock lock{state_mutex};
            if (initialized && signature == current_signature) {
                old_sources = std::move(next_sources);
            } else {
                initialized = true;
                const u64 next_generation = ++generation;
                current_signature = signature;
                old_sources.swap(sources);
                sources.swap(next_sources);

                if (kind == AnyKind::Button && last_button_pressed) {
                    last_button_pressed = false;
                    reset_status = MakeButtonCallback(false);
                } else if (kind == AnyKind::Stick) {
                    reset_status = ComputeCombinedStickLocked();
                }

                for (std::size_t i = 0; i < sources.size(); ++i) {
                    sources[i].device->SetCallback({
                        .on_change = [this, i, next_generation](
                                         const Common::Input::CallbackStatus& status) {
                            OnSourceChange(next_generation, i, status);
                        },
                    });
                }
            }
        }

        DetachAndDestroy(std::move(old_sources));
        if (reset_status) {
            TriggerOnChange(*reset_status);
        }
    }

    void OnSourceChange(u64 source_generation, std::size_t source_index,
                        const Common::Input::CallbackStatus& status) {
        std::optional<Common::Input::CallbackStatus> to_emit;
        {
            std::scoped_lock lock{state_mutex};
            if (source_generation != generation || source_index >= sources.size()) {
                return;
            }

            auto& entry = sources[source_index];
            entry.update_seq = ++sequence_counter;

            switch (kind) {
            case AnyKind::Button: {
                entry.pressed = CallbackToPressed(status);
                const bool combined = AnyButtonPressedLocked();
                if (combined != last_button_pressed) {
                    last_button_pressed = combined;
                    to_emit = MakeButtonCallback(combined);
                }
                break;
            }
            case AnyKind::Stick: {
                if (status.type != Common::Input::InputType::Stick) {
                    return;
                }
                entry.stick = status.stick_status;
                to_emit = ComputeCombinedStickLocked();
                break;
            }
            case AnyKind::Motion: {
                if (status.type != Common::Input::InputType::Motion) {
                    return;
                }
                to_emit = status;
                break;
            }
            }
        }

        if (to_emit) {
            TriggerOnChange(*to_emit);
        }
    }

    std::shared_ptr<AnyDeviceProvider> provider;
    AnyKind kind;
    int index{};
    std::string fallback_param;

    mutable std::mutex state_mutex;
    std::vector<SourceEntry> sources;
    std::string current_signature;
    bool initialized{false};
    u64 generation{0};
    u64 sequence_counter{0};
    bool last_button_pressed{false};

    std::mutex refresh_mutex;
    std::chrono::steady_clock::time_point last_refresh{};
    std::unique_ptr<Common::Input::InputDevice> updater;
};

class AnyOutputDevice final : public Common::Input::OutputDevice {
public:
    explicit AnyOutputDevice(std::shared_ptr<AnyDeviceProvider> provider_)
        : provider{std::move(provider_)} {}

    Common::Input::DriverResult SetLED(const Common::Input::LedStatus& led_status) override {
        std::scoped_lock lock{output_mutex};
        RefreshDevicesLocked();
        auto result = Common::Input::DriverResult::NotSupported;
        for (const auto& device : devices) {
            if (device) {
                const auto r = device->SetLED(led_status);
                if (r == Common::Input::DriverResult::Success) {
                    result = r;
                }
            }
        }
        return result;
    }

    Common::Input::DriverResult SetVibration(
        const Common::Input::VibrationStatus& vibration_status) override {
        std::scoped_lock lock{output_mutex};
        RefreshDevicesLocked();
        auto result = Common::Input::DriverResult::NotSupported;
        for (const auto& device : devices) {
            if (device && device->IsVibrationEnabled()) {
                const auto r = device->SetVibration(vibration_status);
                if (r == Common::Input::DriverResult::Success) {
                    result = r;
                }
            }
        }
        return result;
    }

    bool IsVibrationEnabled() override {
        std::scoped_lock lock{output_mutex};
        RefreshDevicesLocked();
        return std::any_of(devices.begin(), devices.end(), [](const auto& device) {
            return device && device->IsVibrationEnabled();
        });
    }

private:
    void RefreshDevicesLocked() {
        std::vector<Common::ParamPackage> controller_devices;
        if (provider) {
            std::shared_lock provider_lock{provider->mutex};
            if (provider->alive && provider->get_devices && provider->is_controller) {
                for (const auto& dev : provider->get_devices()) {
                    if (IsSafeNonAnyParam(dev) && provider->is_controller(dev)) {
                        controller_devices.push_back(dev);
                    }
                }
            }
        }

        const std::string sig = BuildSignature(controller_devices);
        if (sig == signature) {
            return;
        }
        signature = sig;
        devices.clear();
        devices.reserve(controller_devices.size());
        for (const auto& dev : controller_devices) {
            if (auto out = Common::Input::CreateOutputDevice(dev)) {
                devices.push_back(std::move(out));
            }
        }
    }

    std::shared_ptr<AnyDeviceProvider> provider;
    std::mutex output_mutex;
    std::string signature;
    std::vector<std::unique_ptr<Common::Input::OutputDevice>> devices;
};

} // namespace

AnyInputFactory::AnyInputFactory(std::shared_ptr<AnyDeviceProvider> provider_)
    : provider{std::move(provider_)} {}

std::unique_ptr<Common::Input::InputDevice> AnyInputFactory::Create(
    const Common::ParamPackage& params) {
    // Auxiliary metadata probes (color, battery, camera, nfc) are not bound for "Any".
    if (params.Get("color", false) || params.Get("battery", false) || params.Get("camera", false) ||
        params.Get("nfc", false)) {
        return std::make_unique<Common::Input::InputDevice>();
    }

    const std::string fallback = params.Get("fallback", "");
    if (params.Has("button")) {
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Button, params.Get("button", 0),
                                                fallback);
    }
    if (params.Has("analog")) {
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Stick, params.Get("analog", 0),
                                                fallback);
    }
    if (params.Has("motion")) {
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Motion, params.Get("motion", 0),
                                                fallback);
    }

    return std::make_unique<Common::Input::InputDevice>();
}

AnyOutputFactory::AnyOutputFactory(std::shared_ptr<AnyDeviceProvider> provider_)
    : provider{std::move(provider_)} {}

std::unique_ptr<Common::Input::OutputDevice> AnyOutputFactory::Create(
    const Common::ParamPackage&) {
    return std::make_unique<AnyOutputDevice>(provider);
}

} // namespace InputCommon
