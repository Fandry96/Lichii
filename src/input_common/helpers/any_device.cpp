// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/settings_input.h"
#include "input_common/helpers/any_device.h"

namespace InputCommon {

namespace {

enum class AnyKind {
    Button,
    Stick,
    Motion,
};

struct ButtonOptions {
    bool inverted{false};
    bool toggle{false};
    bool turbo{false};
};

struct StickOverrides {
    std::optional<float> deadzone;
    std::optional<float> range;
};

bool IsSafeNonAnyParam(const Common::ParamPackage& param) {
    return param.Has("engine") && param.Get("engine", "") != "any";
}

float SanitizeAnalogValue(const Common::Input::AnalogStatus& analog) {
    const auto& props = analog.properties;
    float value = std::isnormal(analog.raw_value) ? analog.raw_value : 0.0f;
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
        const float value = SanitizeAnalogValue(callback.analog_status);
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

float TriggerTravelScore(const Common::Input::TriggerStatus& trigger) {
    float value = SanitizeAnalogValue(trigger.analog);
    if (trigger.analog.properties.inverted) {
        value = 1.0f + value;
    }
    return std::clamp(value, 0.0f, 1.0f);
}

/// Mirror HID's SanitizeStick offset + offset-scale normalization so Any picks the same stick
/// that HID considers active outside the deadzone, without mutating the forwarded sample.
float StickActiveScore(const Common::Input::StickStatus& stick,
                       const StickOverrides& overrides) {
    const auto& props_x = stick.x.properties;
    const auto& props_y = stick.y.properties;
    float x = std::isnormal(stick.x.raw_value) ? stick.x.raw_value : 0.0f;
    float y = std::isnormal(stick.y.raw_value) ? stick.y.raw_value : 0.0f;

    x += props_x.offset;
    y += props_y.offset;

    if (std::abs(props_x.offset) < 0.75f) {
        x /= (x > 0.0f) ? (1.0f + props_x.offset) : (1.0f - props_x.offset);
    }
    if (std::abs(props_y.offset) < 0.75f) {
        y /= (y > 0.0f) ? (1.0f + props_y.offset) : (1.0f - props_y.offset);
    }

    const float dz_x = overrides.deadzone.value_or(props_x.deadzone);
    const float dz_y = overrides.deadzone.value_or(props_y.deadzone);
    const float deadzone = (std::max)(dz_x, dz_y);
    const float r = std::hypot(x, y);
    if (r <= deadzone || deadzone >= 1.0f) {
        return 0.0f;
    }

    const float range = overrides.range.value_or((std::max)(props_x.range, props_y.range));
    if (range <= 0.0f) {
        return 0.0f;
    }
    return (r - deadzone) / ((1.0f - deadzone) * range);
}

Common::Input::StickStatus ApplyStickOverrides(Common::Input::StickStatus stick,
                                               const StickOverrides& overrides) {
    if (overrides.deadzone.has_value()) {
        stick.x.properties.deadzone = *overrides.deadzone;
        stick.y.properties.deadzone = *overrides.deadzone;
    }
    if (overrides.range.has_value()) {
        stick.x.properties.range = *overrides.range;
        stick.y.properties.range = *overrides.range;
    }
    return stick;
}

std::vector<Common::ParamPackage> CollectControllerParamsFromSnapshot(
    const AnyDeviceProvider::Snapshot& snapshot, AnyKind kind, int index) {
    std::vector<Common::ParamPackage> result;
    for (const auto& controller : snapshot) {
        switch (kind) {
        case AnyKind::Button: {
            const auto it =
                controller.buttons.find(static_cast<Settings::NativeButton::Values>(index));
            if (it != controller.buttons.end() && IsSafeNonAnyParam(it->second)) {
                result.push_back(it->second);
            }
            break;
        }
        case AnyKind::Stick: {
            const auto it =
                controller.analogs.find(static_cast<Settings::NativeAnalog::Values>(index));
            if (it != controller.analogs.end() && IsSafeNonAnyParam(it->second)) {
                result.push_back(it->second);
            }
            break;
        }
        case AnyKind::Motion: {
            const auto it =
                controller.motions.find(static_cast<Settings::NativeMotion::Values>(index));
            if (it != controller.motions.end() && IsSafeNonAnyParam(it->second)) {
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
                   std::string fallback_param_, ButtonOptions button_options_,
                   StickOverrides stick_overrides_)
        : provider{std::move(provider_)}, kind{kind_}, index{index_},
          fallback_param{std::move(fallback_param_)}, button_options{button_options_},
          stick_overrides{stick_overrides_} {
        // Subscribe before reading the initial snapshot so no refresh between snapshot read
        // and hook registration can be missed; rebuild_mutex serializes any concurrent delivery.
        if (provider) {
            refresh_hook = provider->RegisterRefreshHook([this] { RebuildFromSnapshot(); });
        }

        RebuildFromSnapshot();
    }

    ~AnyInputDevice() override {
        if (refresh_hook) {
            refresh_hook->Cancel();
            refresh_hook.reset();
        }

        std::vector<SourceEntry> old_sources;
        {
            std::scoped_lock rebuild_lock{rebuild_mutex};
            std::scoped_lock lock{state_mutex};
            old_sources.swap(sources);
        }
        DetachAndDestroy(std::move(old_sources));
    }

    /// Samples only already-installed sources so HID timing threads never enumerate SDL backends.
    void ForceUpdate() override {
        if (kind == AnyKind::Motion) {
            std::optional<Common::Input::CallbackStatus> status;
            u64 seq = 0;
            {
                std::scoped_lock lock{state_mutex};
                bool any_button_held = false;
                for (auto& entry : sources) {
                    if (!entry.device) {
                        continue;
                    }
                    if (const auto live = entry.device->ReadButton(); live.has_value()) {
                        entry.pressed = live->inverted ? !live->value : live->value;
                        if (entry.pressed) {
                            any_button_held = true;
                            status = Common::Input::CallbackStatus{
                                .type = Common::Input::InputType::Button,
                                .button_status = *live,
                            };
                            seq = ++emit_sequence;
                            break;
                        }
                    } else if (entry.pressed) {
                        any_button_held = true;
                        status = Common::Input::CallbackStatus{
                            .type = Common::Input::InputType::Button,
                            .button_status = {.value = true},
                        };
                        seq = ++emit_sequence;
                        break;
                    }
                }
                keyboard_motion_active = any_button_held;
            }
            if (status) {
                EmitOrdered(seq, *status);
            }
            return;
        }

        if (kind == AnyKind::Stick) {
            // Sample live child stick axes outside state_mutex; child callbacks update our cache
            // and emit the combined stick, then publish the latest combined state.
            std::vector<std::shared_ptr<Common::Input::InputDevice>> stick_devices;
            {
                std::scoped_lock lock{state_mutex};
                stick_devices.reserve(sources.size());
                for (const auto& entry : sources) {
                    if (entry.device) {
                        stick_devices.push_back(entry.device);
                    }
                }
            }
            for (const auto& dev : stick_devices) {
                dev->ForceUpdate();
            }

            Common::Input::CallbackStatus status{};
            u64 seq = 0;
            {
                std::scoped_lock lock{state_mutex};
                status = ComputeCombinedStickLocked();
                seq = ++emit_sequence;
            }
            EmitOrdered(seq, status);
            return;
        }

        // AnyKind::Button
        Common::Input::CallbackStatus status{};
        u64 seq = 0;
        {
            std::scoped_lock lock{state_mutex};
            SampleLiveButtonsLocked();
            status = BuildButtonOrTriggerCallbackLocked();
            RecordButtonEmissionLocked(status);
            seq = ++emit_sequence;
        }
        EmitOrdered(seq, status);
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
        return MakeButtonStatus(pressed);
    }

private:
    struct SourceEntry {
        std::string param_key;
        std::shared_ptr<Common::Input::InputDevice> device;
        bool pressed{};
        bool has_trigger{};
        bool has_motion{};
        Common::Input::TriggerStatus trigger{};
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

    Common::Input::ButtonStatus MakeButtonStatus(bool pressed) const {
        return Common::Input::ButtonStatus{
            .value = pressed,
            .inverted = button_options.inverted,
            .toggle = button_options.toggle,
            .turbo = button_options.turbo,
        };
    }

    Common::Input::CallbackStatus MakeButtonCallback(bool pressed) const {
        return Common::Input::CallbackStatus{
            .type = Common::Input::InputType::Button,
            .button_status = MakeButtonStatus(pressed),
        };
    }

    void SampleLiveButtonsLocked() {
        for (auto& entry : sources) {
            if (entry.device) {
                if (const auto live = entry.device->ReadButton(); live.has_value()) {
                    entry.pressed = live->inverted ? !live->value : live->value;
                }
            }
        }
    }

    bool AnyButtonPressedLocked() const {
        return std::any_of(sources.begin(), sources.end(),
                           [](const SourceEntry& entry) { return entry.pressed; });
    }

    Common::Input::CallbackStatus BuildButtonOrTriggerCallbackLocked() const {
        const bool combined_pressed = AnyButtonPressedLocked();
        const bool digital_only_pressed = std::any_of(
            sources.begin(), sources.end(),
            [](const SourceEntry& entry) { return !entry.has_trigger && entry.pressed; });

        const SourceEntry* best_trigger = nullptr;
        float best_travel = -1.0f;
        for (const auto& entry : sources) {
            if (!entry.has_trigger) {
                continue;
            }
            const float travel = TriggerTravelScore(entry.trigger);
            if (!best_trigger || travel > best_travel ||
                (travel == best_travel && entry.update_seq > best_trigger->update_seq)) {
                best_trigger = &entry;
                best_travel = travel;
            }
        }

        if (best_trigger != nullptr) {
            Common::Input::TriggerStatus combined = best_trigger->trigger;
            if (digital_only_pressed && best_travel < 1.0f) {
                combined.analog = Common::Input::AnalogStatus{
                    .value = 1.0f,
                    .raw_value = 1.0f,
                    .properties = {.deadzone = 0.0f,
                                   .range = 1.0f,
                                   .inverted = button_options.inverted},
                };
            }
            combined.pressed = MakeButtonStatus(combined_pressed);
            return Common::Input::CallbackStatus{
                .type = Common::Input::InputType::Trigger,
                .trigger_status = combined,
            };
        }

        return MakeButtonCallback(combined_pressed);
    }

    void RecordButtonEmissionLocked(const Common::Input::CallbackStatus& status) {
        last_button_pressed = AnyButtonPressedLocked();
        if (status.type == Common::Input::InputType::Trigger) {
            last_emitted_had_trigger = true;
            last_emitted_trigger_travel = TriggerTravelScore(status.trigger_status);
        } else {
            last_emitted_had_trigger = false;
            last_emitted_trigger_travel = 0.0f;
        }
    }

    Common::Input::CallbackStatus ComputeCombinedStickLocked() const {
        Common::Input::StickStatus best{};
        float best_score = 0.0f;
        u64 best_seq = 0;
        bool found_active = false;

        for (const auto& entry : sources) {
            const float score = StickActiveScore(entry.stick, stick_overrides);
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
            .stick_status = ApplyStickOverrides(best, stick_overrides),
        };
    }

    void EmitOrdered(u64 seq, const Common::Input::CallbackStatus& status) {
        std::scoped_lock emit_lock{emit_mutex};
        if (seq < emitted_sequence) {
            return;
        }
        emitted_sequence = seq;
        TriggerOnChange(status);
    }

    void RebuildFromSnapshot() {
        std::scoped_lock rebuild_lock{rebuild_mutex};

        std::vector<Common::ParamPackage> desired;
        if (!fallback_param.empty()) {
            Common::ParamPackage fallback{fallback_param};
            if (IsSafeNonAnyParam(fallback)) {
                desired.push_back(std::move(fallback));
            }
        }

        if (provider) {
            const auto snap = provider->GetSnapshot();
            if (snap) {
                auto controller_params = CollectControllerParamsFromSnapshot(*snap, kind, index);
                for (auto& param : controller_params) {
                    desired.push_back(std::move(param));
                }
            }
        }

        const std::string signature = BuildSignature(desired);
        std::vector<std::string> desired_keys;
        desired_keys.reserve(desired.size());
        for (const auto& param : desired) {
            desired_keys.push_back(param.Serialize());
        }

        std::vector<std::pair<std::size_t, Common::ParamPackage>> to_create;
        {
            std::scoped_lock lock{state_mutex};
            if (initialized && signature == current_signature) {
                return;
            }
            std::unordered_map<std::string, std::size_t> existing_counts;
            for (const auto& entry : sources) {
                ++existing_counts[entry.param_key];
            }
            for (std::size_t i = 0; i < desired_keys.size(); ++i) {
                auto it = existing_counts.find(desired_keys[i]);
                if (it != existing_counts.end() && it->second > 0) {
                    --(it->second);
                } else {
                    to_create.emplace_back(i, desired[i]);
                }
            }
        }

        std::unordered_map<std::size_t, std::shared_ptr<Common::Input::InputDevice>> created;
        std::vector<std::shared_ptr<Common::Input::InputDevice>> newly_created_sticks;
        for (auto& [idx, param] : to_create) {
            if (auto dev = Common::Input::CreateInputDevice(param)) {
                std::shared_ptr<Common::Input::InputDevice> shared_dev{std::move(dev)};
                if (kind == AnyKind::Stick) {
                    newly_created_sticks.push_back(shared_dev);
                }
                created.emplace(idx, std::move(shared_dev));
            }
        }

        std::vector<SourceEntry> removed_sources;
        std::optional<Common::Input::CallbackStatus> status_to_emit;
        u64 seq = 0;
        {
            std::scoped_lock lock{state_mutex};
            std::unordered_map<std::string, std::vector<SourceEntry>> reusable;
            for (auto& entry : sources) {
                reusable[entry.param_key].push_back(std::move(entry));
            }
            sources.clear();

            std::vector<SourceEntry> next_sources;
            next_sources.reserve(desired.size());
            for (std::size_t i = 0; i < desired_keys.size(); ++i) {
                const auto& key = desired_keys[i];
                if (auto it = reusable.find(key); it != reusable.end() && !it->second.empty()) {
                    next_sources.push_back(std::move(it->second.back()));
                    it->second.pop_back();
                } else if (auto cit = created.find(i); cit != created.end() && cit->second) {
                    next_sources.push_back(
                        SourceEntry{.param_key = key, .device = std::move(cit->second)});
                }
            }
            for (auto& [_, leftovers] : reusable) {
                for (auto& entry : leftovers) {
                    removed_sources.push_back(std::move(entry));
                }
            }

            initialized = true;
            const u64 next_generation = ++generation;
            current_signature = signature;
            sources.swap(next_sources);

            for (std::size_t i = 0; i < sources.size(); ++i) {
                sources[i].device->SetCallback({
                    .on_change = [this, i, next_generation](
                                     const Common::Input::CallbackStatus& status) {
                        OnSourceChange(next_generation, i, status);
                    },
                });
            }

            if (kind == AnyKind::Button) {
                SampleLiveButtonsLocked();
                const auto next_status = BuildButtonOrTriggerCallbackLocked();
                const bool next_pressed = AnyButtonPressedLocked();
                const bool next_has_trigger =
                    next_status.type == Common::Input::InputType::Trigger;
                const float next_travel =
                    next_has_trigger ? TriggerTravelScore(next_status.trigger_status) : 0.0f;
                const bool trigger_changed =
                    (next_has_trigger != last_emitted_had_trigger) ||
                    (std::abs(next_travel - last_emitted_trigger_travel) > 1e-4f);

                if (next_pressed != last_button_pressed || trigger_changed) {
                    RecordButtonEmissionLocked(next_status);
                    status_to_emit = next_status;
                    seq = ++emit_sequence;
                }
            } else if (kind == AnyKind::Stick && newly_created_sticks.empty()) {
                status_to_emit = ComputeCombinedStickLocked();
                seq = ++emit_sequence;
            } else if (kind == AnyKind::Motion) {
                keyboard_motion_active = std::any_of(
                    sources.begin(), sources.end(),
                    [](const SourceEntry& entry) { return entry.pressed; });
                const bool removed_physical_motion = std::any_of(
                    removed_sources.begin(), removed_sources.end(),
                    [](const SourceEntry& entry) { return entry.has_motion; });
                const bool surviving_physical_motion = std::any_of(
                    sources.begin(), sources.end(),
                    [](const SourceEntry& entry) { return entry.has_motion; });
                if (removed_physical_motion && !surviving_physical_motion &&
                    !keyboard_motion_active) {
                    status_to_emit = Common::Input::CallbackStatus{
                        .type = Common::Input::InputType::Motion,
                        .motion_status = {},
                    };
                    seq = ++emit_sequence;
                }
            }
        }

        DetachAndDestroy(std::move(removed_sources));

        // Sample newly attached sticks from live hardware state before publishing the aggregate.
        if (kind == AnyKind::Stick && !newly_created_sticks.empty()) {
            for (const auto& dev : newly_created_sticks) {
                dev->ForceUpdate();
            }
            Common::Input::CallbackStatus combined{};
            u64 stick_seq = 0;
            {
                std::scoped_lock lock{state_mutex};
                combined = ComputeCombinedStickLocked();
                stick_seq = ++emit_sequence;
            }
            EmitOrdered(stick_seq, combined);
            return;
        }

        if (status_to_emit) {
            EmitOrdered(seq, *status_to_emit);
        }
    }

    void OnSourceChange(u64 source_generation, std::size_t source_index,
                        const Common::Input::CallbackStatus& status) {
        std::optional<Common::Input::CallbackStatus> to_emit;
        u64 seq = 0;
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
                if (status.type == Common::Input::InputType::Trigger) {
                    entry.has_trigger = true;
                    entry.trigger = status.trigger_status;
                    const auto next_status = BuildButtonOrTriggerCallbackLocked();
                    RecordButtonEmissionLocked(next_status);
                    to_emit = next_status;
                    seq = ++emit_sequence;
                } else {
                    const auto next_status = BuildButtonOrTriggerCallbackLocked();
                    const bool next_pressed = AnyButtonPressedLocked();
                    const bool next_has_trigger =
                        next_status.type == Common::Input::InputType::Trigger;
                    const float next_travel =
                        next_has_trigger ? TriggerTravelScore(next_status.trigger_status) : 0.0f;
                    const bool trigger_changed =
                        (next_has_trigger != last_emitted_had_trigger) ||
                        (std::abs(next_travel - last_emitted_trigger_travel) > 1e-4f);

                    if (next_pressed != last_button_pressed || trigger_changed) {
                        RecordButtonEmissionLocked(next_status);
                        to_emit = next_status;
                        seq = ++emit_sequence;
                    }
                }
                break;
            }
            case AnyKind::Stick: {
                if (status.type != Common::Input::InputType::Stick) {
                    return;
                }
                entry.stick = status.stick_status;
                to_emit = ComputeCombinedStickLocked();
                seq = ++emit_sequence;
                break;
            }
            case AnyKind::Motion: {
                if (status.type == Common::Input::InputType::Button) {
                    entry.pressed = CallbackToPressed(status);
                    keyboard_motion_active = std::any_of(
                        sources.begin(), sources.end(),
                        [](const SourceEntry& s) { return s.pressed; });
                    to_emit = status;
                    seq = ++emit_sequence;
                } else if (status.type == Common::Input::InputType::Motion) {
                    entry.has_motion = true;
                    if (keyboard_motion_active) {
                        return;
                    }
                    to_emit = status;
                    seq = ++emit_sequence;
                } else {
                    return;
                }
                break;
            }
            }
        }

        if (to_emit) {
            EmitOrdered(seq, *to_emit);
        }
    }

    std::shared_ptr<AnyDeviceProvider> provider;
    AnyKind kind;
    int index{};
    std::string fallback_param;
    ButtonOptions button_options{};
    StickOverrides stick_overrides{};

    std::mutex rebuild_mutex;
    mutable std::mutex state_mutex;
    std::vector<SourceEntry> sources;
    std::string current_signature;
    bool initialized{false};
    u64 generation{0};
    u64 sequence_counter{0};
    u64 emit_sequence{0};
    bool last_button_pressed{false};
    bool last_emitted_had_trigger{false};
    float last_emitted_trigger_travel{0.0f};
    bool keyboard_motion_active{false};

    std::mutex emit_mutex;
    u64 emitted_sequence{0};

    std::shared_ptr<AnyDeviceProvider::RefreshSubscription> refresh_hook;
};

class AnyOutputDevice final : public Common::Input::OutputDevice {
public:
    explicit AnyOutputDevice(std::shared_ptr<AnyDeviceProvider> provider_)
        : provider{std::move(provider_)} {}

    Common::Input::DriverResult SetLED(const Common::Input::LedStatus& led_status) override {
        std::scoped_lock lock{output_mutex};
        RefreshFromSnapshotLocked();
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
        RefreshFromSnapshotLocked();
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
        RefreshFromSnapshotLocked();
        return std::any_of(devices.begin(), devices.end(), [](const auto& device) {
            return device && device->IsVibrationEnabled();
        });
    }

private:
    void RefreshFromSnapshotLocked() {
        std::vector<Common::ParamPackage> controller_devices;
        if (provider) {
            if (const auto snap = provider->GetSnapshot()) {
                controller_devices.reserve(snap->size());
                for (const auto& entry : *snap) {
                    if (IsSafeNonAnyParam(entry.device_param)) {
                        controller_devices.push_back(entry.device_param);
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
        const ButtonOptions options{
            .inverted = params.Get("inverted", false),
            .toggle = params.Get("toggle", false),
            .turbo = params.Get("turbo", false),
        };
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Button, params.Get("button", 0),
                                                fallback, options, StickOverrides{});
    }
    if (params.Has("analog")) {
        StickOverrides overrides{};
        if (params.Has("deadzone")) {
            overrides.deadzone = params.Get("deadzone", 0.15f);
        }
        if (params.Has("range")) {
            overrides.range = params.Get("range", 0.95f);
        }
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Stick, params.Get("analog", 0),
                                                fallback, ButtonOptions{}, overrides);
    }
    if (params.Has("motion")) {
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Motion, params.Get("motion", 0),
                                                fallback, ButtonOptions{}, StickOverrides{});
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
