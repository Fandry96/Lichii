// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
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

struct FloatOverride {
    bool has_value{false};
    float value{0.0f};

    constexpr float ValueOr(float fallback) const {
        return has_value ? value : fallback;
    }
};

struct StickOverrides {
    FloatOverride deadzone{};
    FloatOverride range{};
    FloatOverride offset_x{};
    FloatOverride offset_y{};
    bool invert_x{false};
    bool invert_y{false};
};

bool IsSafeNonAnyParam(const Common::ParamPackage& param) {
    if (!param.Has("engine")) {
        return false;
    }
    const std::string engine = param.Get("engine", "");
    return engine != "any" && !(engine == "android" && param.Get("port", 0) == 100);
}

float SanitizeAnalogValue(const Common::Input::AnalogStatus& analog) {
    const auto& props = analog.properties;
    float value = std::isnormal(analog.raw_value) ? analog.raw_value : 0.0f;
    value -= props.offset;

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

constexpr float kMotionActiveThreshold = 0.05f;

float MotionGyroMagnitude(const Common::Input::MotionStatus& motion) {
    const float gx = std::isnormal(motion.gyro.x.raw_value) ? motion.gyro.x.raw_value : 0.0f;
    const float gy = std::isnormal(motion.gyro.y.raw_value) ? motion.gyro.y.raw_value : 0.0f;
    const float gz = std::isnormal(motion.gyro.z.raw_value) ? motion.gyro.z.raw_value : 0.0f;
    return std::sqrt(gx * gx + gy * gy + gz * gz);
}

/// Mirror HID's SanitizeStick offset + offset-scale normalization so Any picks the same stick
/// that HID considers active outside the deadzone, without mutating the forwarded sample.
float StickActiveScore(const Common::Input::StickStatus& stick,
                       const StickOverrides& overrides) {
    const auto& props_x = stick.x.properties;
    const auto& props_y = stick.y.properties;
    const float offset_x = overrides.offset_x.ValueOr(props_x.offset);
    const float offset_y = overrides.offset_y.ValueOr(props_y.offset);
    float x = std::isnormal(stick.x.raw_value) ? stick.x.raw_value : 0.0f;
    float y = std::isnormal(stick.y.raw_value) ? stick.y.raw_value : 0.0f;

    x += offset_x;
    y += offset_y;

    if (std::abs(offset_x) < 0.75f) {
        x /= (x > 0.0f) ? (1.0f + offset_x) : (1.0f - offset_x);
    }
    if (std::abs(offset_y) < 0.75f) {
        y /= (y > 0.0f) ? (1.0f + offset_y) : (1.0f - offset_y);
    }

    const float dz_x = overrides.deadzone.ValueOr(props_x.deadzone);
    const float dz_y = overrides.deadzone.ValueOr(props_y.deadzone);
    const float deadzone = (std::max)(dz_x, dz_y);
    const float r = std::hypot(x, y);
    if (r <= deadzone || deadzone >= 1.0f) {
        return 0.0f;
    }

    const float range = overrides.range.ValueOr((std::max)(props_x.range, props_y.range));
    if (range <= 0.0f) {
        return 0.0f;
    }
    return (r - deadzone) / ((1.0f - deadzone) * range);
}

Common::Input::StickStatus ApplyStickOverrides(Common::Input::StickStatus stick,
                                               const StickOverrides& overrides) {
    if (overrides.deadzone.has_value) {
        stick.x.properties.deadzone = overrides.deadzone.value;
        stick.y.properties.deadzone = overrides.deadzone.value;
    }
    if (overrides.range.has_value) {
        stick.x.properties.range = overrides.range.value;
        stick.y.properties.range = overrides.range.value;
    }
    if (overrides.offset_x.has_value) {
        stick.x.properties.offset = overrides.offset_x.value;
    }
    if (overrides.offset_y.has_value) {
        stick.y.properties.offset = overrides.offset_y.value;
    }
    if (overrides.invert_x) {
        stick.x.properties.inverted = !stick.x.properties.inverted;
    }
    if (overrides.invert_y) {
        stick.y.properties.inverted = !stick.y.properties.inverted;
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

std::string BuildOutputIdentityKey(const Common::ParamPackage& device) {
    return device.Get("engine", "") + "|" + device.Get("guid", "") + "|" +
           std::to_string(device.Get("port", 0)) + "|" + std::to_string(device.Get("pad", 0));
}

bool HandMatchesSide(Common::Input::VibrationSide hand_side,
                     Common::Input::VibrationSide requested_side) {
    if (hand_side == Common::Input::VibrationSide::Both ||
        requested_side == Common::Input::VibrationSide::Both) {
        return true;
    }
    return hand_side == requested_side;
}

Common::Input::VibrationSide ButtonVibrationSide(int button_id) {
    switch (static_cast<Settings::NativeButton::Values>(button_id)) {
    case Settings::NativeButton::DLeft:
    case Settings::NativeButton::DUp:
    case Settings::NativeButton::DRight:
    case Settings::NativeButton::DDown:
    case Settings::NativeButton::L:
    case Settings::NativeButton::ZL:
    case Settings::NativeButton::LStick:
    case Settings::NativeButton::Minus:
    case Settings::NativeButton::Screenshot:
    case Settings::NativeButton::SLLeft:
    case Settings::NativeButton::SRLeft:
        return Common::Input::VibrationSide::Left;
    case Settings::NativeButton::A:
    case Settings::NativeButton::B:
    case Settings::NativeButton::X:
    case Settings::NativeButton::Y:
    case Settings::NativeButton::R:
    case Settings::NativeButton::ZR:
    case Settings::NativeButton::RStick:
    case Settings::NativeButton::Plus:
    case Settings::NativeButton::Home:
    case Settings::NativeButton::SLRight:
    case Settings::NativeButton::SRRight:
        return Common::Input::VibrationSide::Right;
    default:
        return Common::Input::VibrationSide::Both;
    }
}

Common::Input::VibrationSide ResolveConfiguredOutputSide(const Common::ParamPackage& params) {
    if (params.Has("side")) {
        const std::string side_str = params.Get("side", "");
        if (side_str == "left") {
            return Common::Input::VibrationSide::Left;
        }
        if (side_str == "right") {
            return Common::Input::VibrationSide::Right;
        }
        return Common::Input::VibrationSide::Both;
    }
    if (params.Has("button")) {
        return ButtonVibrationSide(params.Get("button", -1));
    }
    return Common::Input::VibrationSide::Both;
}

Common::Input::VibrationSide DetectStandaloneHandSide(const Common::ParamPackage& dev) {
    const std::string engine = dev.Get("engine", "");
    const int pad = dev.Get("pad", 0);
    if (engine == "joycon2link") {
        if (pad == 0) {
            return Common::Input::VibrationSide::Left;
        }
        if (pad == 1) {
            return Common::Input::VibrationSide::Right;
        }
    } else if (engine == "joycon") {
        if (pad == 1) {
            return Common::Input::VibrationSide::Left;
        }
        if (pad == 2) {
            return Common::Input::VibrationSide::Right;
        }
    }

    const std::string display = dev.Get("display", "");
    if (display.find("Joy-Con Left") != std::string::npos ||
        display.find("Joy-Con (L)") != std::string::npos ||
        display.find("Joy-Con 2 Left") != std::string::npos ||
        display.find("Joy-Con 2 (L)") != std::string::npos ||
        display.find("Left Joycon") != std::string::npos ||
        display.find("(Left)") != std::string::npos) {
        return Common::Input::VibrationSide::Left;
    }
    if (display.find("Joy-Con Right") != std::string::npos ||
        display.find("Joy-Con (R)") != std::string::npos ||
        display.find("Joy-Con 2 Right") != std::string::npos ||
        display.find("Joy-Con 2 (R)") != std::string::npos ||
        display.find("Right Joycon") != std::string::npos ||
        display.find("(Right)") != std::string::npos) {
        return Common::Input::VibrationSide::Right;
    }
    return Common::Input::VibrationSide::Both;
}

struct PadOverride {
    bool has_pad{false};
    int pad{0};
};

bool TryFindHandParamFromMappings(const CachedAnyController& entry,
                                  Common::Input::VibrationSide side,
                                  Common::ParamPackage& out_param) {
    static constexpr Settings::NativeButton::Values kLeftButtons[] = {
        Settings::NativeButton::DRight, Settings::NativeButton::DLeft,
        Settings::NativeButton::DUp,    Settings::NativeButton::DDown,
        Settings::NativeButton::ZL,     Settings::NativeButton::L,
        Settings::NativeButton::LStick, Settings::NativeButton::Minus,
        Settings::NativeButton::SLLeft, Settings::NativeButton::SRLeft,
    };
    static constexpr Settings::NativeButton::Values kRightButtons[] = {
        Settings::NativeButton::A,       Settings::NativeButton::B,
        Settings::NativeButton::X,       Settings::NativeButton::Y,
        Settings::NativeButton::ZR,      Settings::NativeButton::R,
        Settings::NativeButton::RStick,  Settings::NativeButton::Plus,
        Settings::NativeButton::Home,    Settings::NativeButton::SLRight,
        Settings::NativeButton::SRRight,
    };

    const auto check_param = [&](const Common::ParamPackage& candidate) {
        if (IsSafeNonAnyParam(candidate) && candidate.Has("guid") &&
            !candidate.Get("guid", "").empty()) {
            out_param = candidate;
            return true;
        }
        return false;
    };

    if (side == Common::Input::VibrationSide::Left) {
        for (const auto btn : kLeftButtons) {
            if (const auto it = entry.buttons.find(btn);
                it != entry.buttons.end() && check_param(it->second)) {
                return true;
            }
        }
        if (const auto it = entry.analogs.find(Settings::NativeAnalog::LStick);
            it != entry.analogs.end() && check_param(it->second)) {
            return true;
        }
        if (const auto it = entry.motions.find(Settings::NativeMotion::MotionLeft);
            it != entry.motions.end() && check_param(it->second)) {
            return true;
        }
    } else {
        for (const auto btn : kRightButtons) {
            if (const auto it = entry.buttons.find(btn);
                it != entry.buttons.end() && check_param(it->second)) {
                return true;
            }
        }
        if (const auto it = entry.analogs.find(Settings::NativeAnalog::RStick);
            it != entry.analogs.end() && check_param(it->second)) {
            return true;
        }
        if (const auto it = entry.motions.find(Settings::NativeMotion::MotionRight);
            it != entry.motions.end() && check_param(it->second)) {
            return true;
        }
    }
    return false;
}

Common::ParamPackage BuildSingleHandOutputParam(const Common::ParamPackage& base_dev,
                                                const std::string& guid, int port,
                                                PadOverride pad_override) {
    Common::ParamPackage out = base_dev;
    out.Erase("guid2");
    out.Set("guid", guid);
    out.Set("port", port);
    if (pad_override.has_pad) {
        out.Set("pad", pad_override.pad);
    } else {
        out.Erase("pad");
    }
    return out;
}

class AnyInputDevice final : public Common::Input::InputDevice {
public:
    AnyInputDevice(std::shared_ptr<AnyDeviceProvider> provider_, AnyKind kind_, int index_,
                   std::string fallback_param_, ButtonOptions button_options_,
                   StickOverrides stick_overrides_, FloatOverride motion_threshold_ = {})
        : provider{std::move(provider_)}, kind{kind_}, index{index_},
          fallback_param{std::move(fallback_param_)}, button_options{button_options_},
          stick_overrides{stick_overrides_}, motion_threshold{motion_threshold_} {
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
            std::vector<std::shared_ptr<Common::Input::InputDevice>> motion_devices;
            u64 keyboard_emit_before = 0;
            {
                std::scoped_lock lock{state_mutex};
                keyboard_emit_before = keyboard_motion_emit_count;
                motion_devices.reserve(sources.size());
                for (const auto& entry : sources) {
                    if (entry.device) {
                        motion_devices.push_back(entry.device);
                    }
                }
            }
            for (const auto& dev : motion_devices) {
                dev->ForceUpdate();
            }

            std::optional<Common::Input::CallbackStatus> status;
            u64 seq = 0;
            {
                std::scoped_lock lock{state_mutex};
                bool any_button_held = false;
                for (const auto& entry : sources) {
                    if (entry.pressed) {
                        any_button_held = true;
                        break;
                    }
                }
                keyboard_motion_active = any_button_held;
                if (any_button_held && keyboard_motion_emit_count == keyboard_emit_before) {
                    status = Common::Input::CallbackStatus{
                        .type = Common::Input::InputType::Button,
                        .button_status = {.value = true},
                    };
                    seq = ++emit_sequence;
                }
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
        std::vector<std::shared_ptr<Common::Input::InputDevice>> button_devices;
        {
            std::scoped_lock lock{state_mutex};
            button_devices.reserve(sources.size());
            for (const auto& entry : sources) {
                if (entry.device) {
                    button_devices.push_back(entry.device);
                }
            }
        }
        for (const auto& dev : button_devices) {
            dev->ForceUpdate();
        }

        Common::Input::CallbackStatus status{};
        u64 seq = 0;
        {
            std::scoped_lock lock{state_mutex};
            status = BuildButtonOrTriggerCallbackLocked();
            RecordButtonEmissionLocked(status);
            seq = ++emit_sequence;
        }
        EmitOrdered(seq, status);
    }

private:
    struct SourceEntry {
        u64 source_id{0};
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
            } else if (button_options.inverted) {
                combined.analog.properties.inverted = !combined.analog.properties.inverted;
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

    Common::Input::MotionStatus ApplyMotionOverrides(Common::Input::MotionStatus motion) const {
        if (motion_threshold.has_value) {
            const float threshold = motion_threshold.value;
            motion.accel.x.properties.threshold = threshold;
            motion.accel.y.properties.threshold = threshold;
            motion.accel.z.properties.threshold = threshold;
            motion.gyro.x.properties.threshold = threshold;
            motion.gyro.y.properties.threshold = threshold;
            motion.gyro.z.properties.threshold = threshold;
        }
        return motion;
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
        std::vector<std::string> desired_keys;
        std::unordered_set<std::string> seen_keys;
        const auto add_desired = [&](Common::ParamPackage param) {
            if (!IsSafeNonAnyParam(param)) {
                return;
            }
            std::string key = param.Serialize();
            if (seen_keys.insert(key).second) {
                desired.push_back(std::move(param));
                desired_keys.push_back(std::move(key));
            }
        };

        if (!fallback_param.empty()) {
            add_desired(Common::ParamPackage{fallback_param});
        }

        if (provider) {
            const auto snap = provider->GetSnapshot();
            if (snap) {
                auto controller_params = CollectControllerParamsFromSnapshot(*snap, kind, index);
                for (auto& param : controller_params) {
                    add_desired(std::move(param));
                }
            }
        }

        std::string signature;
        for (const auto& key : desired_keys) {
            signature += key;
            signature.push_back('\n');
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
        std::vector<std::shared_ptr<Common::Input::InputDevice>> newly_created_buttons;
        std::vector<std::shared_ptr<Common::Input::InputDevice>> newly_created_sticks;
        for (auto& [idx, param] : to_create) {
            if (auto dev = Common::Input::CreateInputDevice(param)) {
                std::shared_ptr<Common::Input::InputDevice> shared_dev{std::move(dev)};
                if (kind == AnyKind::Button) {
                    newly_created_buttons.push_back(shared_dev);
                } else if (kind == AnyKind::Stick) {
                    newly_created_sticks.push_back(shared_dev);
                }
                created.emplace(idx, std::move(shared_dev));
            }
        }

        std::vector<SourceEntry> removed_sources;
        std::vector<std::pair<u64, std::shared_ptr<Common::Input::InputDevice>>> newly_installed;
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
                    const u64 sid = ++next_source_id;
                    auto dev = std::move(cit->second);
                    newly_installed.emplace_back(sid, dev);
                    next_sources.push_back(
                        SourceEntry{.source_id = sid, .param_key = key, .device = std::move(dev)});
                }
            }
            for (auto& [_, leftovers] : reusable) {
                for (auto& entry : leftovers) {
                    removed_sources.push_back(std::move(entry));
                }
            }

            initialized = true;
            current_signature = signature;
            sources.swap(next_sources);

            if (kind == AnyKind::Button && newly_created_buttons.empty()) {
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
                const bool active_still_present =
                    active_motion_source_id != 0 &&
                    std::any_of(sources.begin(), sources.end(), [this](const SourceEntry& entry) {
                        return entry.source_id == active_motion_source_id;
                    });
                const bool active_motion_removed =
                    active_motion_source_id != 0 && !active_still_present;
                if (active_motion_removed) {
                    active_motion_source_id = 0;
                    active_motion_is_moving = false;
                }
                const bool removed_physical_motion = std::any_of(
                    removed_sources.begin(), removed_sources.end(),
                    [](const SourceEntry& entry) { return entry.has_motion; });
                const bool surviving_physical_motion = std::any_of(
                    sources.begin(), sources.end(),
                    [](const SourceEntry& entry) { return entry.has_motion; });
                if ((active_motion_removed ||
                     (removed_physical_motion && !surviving_physical_motion)) &&
                    !keyboard_motion_active) {
                    status_to_emit = Common::Input::CallbackStatus{
                        .type = Common::Input::InputType::Motion,
                        .motion_status = ApplyMotionOverrides(Common::Input::MotionStatus{}),
                    };
                    seq = ++emit_sequence;
                }
            }
        }

        DetachAndDestroy(std::move(removed_sources));

        for (const auto& [sid, dev] : newly_installed) {
            dev->SetCallback({
                .on_change = [this, sid](const Common::Input::CallbackStatus& status) {
                    OnSourceChange(sid, status);
                },
            });
        }

        // Sample newly attached buttons from live hardware state, then reconcile removals.
        if (kind == AnyKind::Button && !newly_created_buttons.empty()) {
            for (const auto& dev : newly_created_buttons) {
                dev->ForceUpdate();
            }
            std::optional<Common::Input::CallbackStatus> reconciled;
            u64 btn_seq = 0;
            {
                std::scoped_lock lock{state_mutex};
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
                    reconciled = next_status;
                    btn_seq = ++emit_sequence;
                }
            }
            if (reconciled) {
                EmitOrdered(btn_seq, *reconciled);
            }
            return;
        }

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

    void OnSourceChange(u64 source_id, const Common::Input::CallbackStatus& status) {
        std::optional<Common::Input::CallbackStatus> to_emit;
        u64 seq = 0;
        {
            std::scoped_lock lock{state_mutex};
            const auto it = std::find_if(sources.begin(), sources.end(),
                                         [source_id](const SourceEntry& candidate) {
                                             return candidate.source_id == source_id;
                                         });
            if (it == sources.end()) {
                return;
            }

            auto& entry = *it;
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
                    const bool was_active = keyboard_motion_active;
                    entry.pressed = CallbackToPressed(status);
                    keyboard_motion_active = std::any_of(
                        sources.begin(), sources.end(),
                        [](const SourceEntry& s) { return s.pressed; });
                    if (keyboard_motion_active) {
                        if (entry.pressed) {
                            ++keyboard_motion_emit_count;
                            to_emit = status;
                            seq = ++emit_sequence;
                        } else {
                            return;
                        }
                    } else if (was_active) {
                        to_emit = Common::Input::CallbackStatus{
                            .type = Common::Input::InputType::Button,
                            .button_status = {.value = false},
                        };
                        seq = ++emit_sequence;
                    } else {
                        return;
                    }
                } else if (status.type == Common::Input::InputType::Motion) {
                    entry.has_motion = true;
                    if (keyboard_motion_active) {
                        return;
                    }
                    const bool is_moving =
                        MotionGyroMagnitude(status.motion_status) > kMotionActiveThreshold;
                    if (active_motion_source_id == 0 ||
                        active_motion_source_id == entry.source_id) {
                        active_motion_source_id = entry.source_id;
                        active_motion_is_moving = is_moving;
                    } else if (is_moving && !active_motion_is_moving) {
                        active_motion_source_id = entry.source_id;
                        active_motion_is_moving = true;
                    } else {
                        return;
                    }
                    to_emit = Common::Input::CallbackStatus{
                        .type = Common::Input::InputType::Motion,
                        .motion_status = ApplyMotionOverrides(status.motion_status),
                    };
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
    FloatOverride motion_threshold{};

    std::mutex rebuild_mutex;
    mutable std::mutex state_mutex;
    std::vector<SourceEntry> sources;
    std::string current_signature;
    bool initialized{false};
    u64 next_source_id{0};
    u64 sequence_counter{0};
    u64 emit_sequence{0};
    bool last_button_pressed{false};
    bool last_emitted_had_trigger{false};
    float last_emitted_trigger_travel{0.0f};
    bool keyboard_motion_active{false};
    u64 keyboard_motion_emit_count{0};
    u64 active_motion_source_id{0};
    bool active_motion_is_moving{false};

    std::mutex emit_mutex;
    u64 emitted_sequence{0};

    std::shared_ptr<AnyDeviceProvider::RefreshSubscription> refresh_hook;
};

class AnyOutputDevice final : public Common::Input::OutputDevice {
public:
    AnyOutputDevice(std::shared_ptr<AnyDeviceProvider> provider_,
                    Common::Input::VibrationSide configured_side_)
        : provider{std::move(provider_)}, configured_side{configured_side_} {}

    Common::Input::DriverResult SetLED(const Common::Input::LedStatus& led_status) override {
        std::scoped_lock lock{output_mutex};
        RefreshFromSnapshotLocked();
        auto result = Common::Input::DriverResult::NotSupported;
        for (const auto& target : targets) {
            if (target.device) {
                const auto r = target.device->SetLED(led_status);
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
        for (const auto& target : targets) {
            if (!HandMatchesSide(target.hand_side, vibration_status.side)) {
                continue;
            }
            if (target.device && target.device->IsVibrationEnabled()) {
                const auto r = target.device->SetVibration(vibration_status);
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
        return std::any_of(targets.begin(), targets.end(), [](const OutputTarget& target) {
            return target.device && target.device->IsVibrationEnabled();
        });
    }

    bool IsVibrationStreamed() override {
        std::scoped_lock lock{output_mutex};
        RefreshFromSnapshotLocked();
        bool has_enabled_target = false;
        for (const auto& target : targets) {
            if (!target.device || !target.device->IsVibrationEnabled()) {
                continue;
            }
            has_enabled_target = true;
            if (!target.device->IsVibrationStreamed()) {
                return false;
            }
        }
        return has_enabled_target;
    }

    bool HoldsVibration(Common::Input::VibrationSide side) override {
        std::scoped_lock lock{output_mutex};
        RefreshFromSnapshotLocked();
        bool has_enabled_target = false;
        for (const auto& target : targets) {
            if (!HandMatchesSide(target.hand_side, side)) {
                continue;
            }
            if (!target.device || !target.device->IsVibrationEnabled()) {
                continue;
            }
            has_enabled_target = true;
            if (!target.device->HoldsVibration(side)) {
                return false;
            }
        }
        return has_enabled_target;
    }

private:
    struct OutputTargetSpec {
        Common::Input::VibrationSide hand_side{Common::Input::VibrationSide::Both};
        Common::ParamPackage param;
    };

    struct OutputTarget {
        Common::Input::VibrationSide hand_side{Common::Input::VibrationSide::Both};
        std::unique_ptr<Common::Input::OutputDevice> device;
    };

    void RefreshFromSnapshotLocked() {
        std::vector<OutputTargetSpec> specs;
        std::unordered_set<std::string> seen_output_keys;
        const auto add_target = [&](Common::Input::VibrationSide hand_side,
                                    Common::ParamPackage param) {
            if (!IsSafeNonAnyParam(param) || !HandMatchesSide(hand_side, configured_side)) {
                return;
            }
            if (seen_output_keys.insert(BuildOutputIdentityKey(param)).second) {
                specs.push_back(
                    OutputTargetSpec{.hand_side = hand_side, .param = std::move(param)});
            }
        };

        if (provider) {
            if (const auto snap = provider->GetSnapshot()) {
                specs.reserve(snap->size() * 2);
                for (const auto& entry : *snap) {
                    const auto& dev = entry.device_param;
                    if (!IsSafeNonAnyParam(dev)) {
                        continue;
                    }
                    const std::string guid2 =
                        dev.Has("guid2") ? dev.Get("guid2", "") : std::string{};
                    if (!guid2.empty()) {
                        const std::string engine = dev.Get("engine", "");
                        const int port = dev.Get("port", 0);
                        const int pad = dev.Get("pad", 0);
                        const std::string guid1 = dev.Get("guid", "");

                        Common::ParamPackage mapped_hand;
                        Common::ParamPackage left_out;
                        if (TryFindHandParamFromMappings(entry, Common::Input::VibrationSide::Left,
                                                         mapped_hand)) {
                            const PadOverride mapped_pad{mapped_hand.Has("pad"),
                                                         mapped_hand.Get("pad", 0)};
                            left_out = BuildSingleHandOutputParam(
                                dev, mapped_hand.Get("guid", ""), mapped_hand.Get("port", port),
                                mapped_pad);
                        } else if (engine == "joycon2link" || pad == 2 || pad == 4) {
                            left_out = BuildSingleHandOutputParam(
                                dev, guid1, port, PadOverride{true, engine == "joycon" ? 1 : 0});
                        } else if (engine == "joycon" || pad == 5) {
                            left_out = BuildSingleHandOutputParam(dev, guid1, port,
                                                                  PadOverride{true, 1});
                        } else {
                            const PadOverride fallback_pad{dev.Has("pad"), pad};
                            left_out =
                                BuildSingleHandOutputParam(dev, guid2, port, fallback_pad);
                        }

                        Common::ParamPackage right_out;
                        if (TryFindHandParamFromMappings(
                                entry, Common::Input::VibrationSide::Right, mapped_hand)) {
                            const PadOverride mapped_pad{mapped_hand.Has("pad"),
                                                         mapped_hand.Get("pad", 0)};
                            right_out = BuildSingleHandOutputParam(
                                dev, mapped_hand.Get("guid", ""), mapped_hand.Get("port", port),
                                mapped_pad);
                        } else if (engine == "joycon2link" || pad == 2 || pad == 4) {
                            right_out = BuildSingleHandOutputParam(
                                dev, guid2, port, PadOverride{true, engine == "joycon" ? 2 : 1});
                        } else if (engine == "joycon" || pad == 5) {
                            right_out = BuildSingleHandOutputParam(dev, guid2, port,
                                                                   PadOverride{true, 2});
                        } else {
                            const PadOverride fallback_pad{dev.Has("pad"), pad};
                            right_out =
                                BuildSingleHandOutputParam(dev, guid1, port, fallback_pad);
                        }

                        add_target(Common::Input::VibrationSide::Left, std::move(left_out));
                        add_target(Common::Input::VibrationSide::Right, std::move(right_out));
                        continue;
                    }

                    add_target(DetectStandaloneHandSide(dev), dev);
                }
            }
        }

        std::string sig;
        for (const auto& spec : specs) {
            sig += std::to_string(static_cast<int>(spec.hand_side));
            sig.push_back('|');
            sig += spec.param.Serialize();
            sig.push_back('\n');
        }
        if (sig == signature) {
            return;
        }
        signature = std::move(sig);
        targets.clear();
        targets.reserve(specs.size());
        for (const auto& spec : specs) {
            if (auto out = Common::Input::CreateOutputDevice(spec.param)) {
                targets.push_back(
                    OutputTarget{.hand_side = spec.hand_side, .device = std::move(out)});
            }
        }
    }

    std::shared_ptr<AnyDeviceProvider> provider;
    Common::Input::VibrationSide configured_side{Common::Input::VibrationSide::Both};
    std::mutex output_mutex;
    std::string signature;
    std::vector<OutputTarget> targets;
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
            .inverted = params.Get("inverted", false) != 0,
            .toggle = params.Get("toggle", false) != 0,
            .turbo = params.Get("turbo", false) != 0,
        };
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Button, params.Get("button", 0),
                                                fallback, options, StickOverrides{});
    }
    if (params.Has("analog")) {
        StickOverrides overrides{};
        if (params.Has("deadzone")) {
            overrides.deadzone = {true, std::clamp(params.Get("deadzone", 0.15f), 0.0f, 1.0f)};
        }
        if (params.Has("range")) {
            overrides.range = {true, std::clamp(params.Get("range", 0.95f), 0.25f, 1.50f)};
        }
        if (params.Has("offset_x")) {
            overrides.offset_x = {true, std::clamp(params.Get("offset_x", 0.0f), -1.0f, 1.0f)};
        }
        if (params.Has("offset_y")) {
            overrides.offset_y = {true, std::clamp(params.Get("offset_y", 0.0f), -1.0f, 1.0f)};
        }
        overrides.invert_x = params.Get("invert_x", "+") == "-";
        overrides.invert_y = params.Get("invert_y", "+") == "-";
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Stick, params.Get("analog", 0),
                                                fallback, ButtonOptions{}, overrides);
    }
    if (params.Has("motion")) {
        FloatOverride motion_threshold{};
        if (params.Has("threshold")) {
            motion_threshold = {true, std::clamp(params.Get("threshold", 0.007f), 0.0f, 1.0f)};
        }
        return std::make_unique<AnyInputDevice>(provider, AnyKind::Motion, params.Get("motion", 0),
                                                fallback, ButtonOptions{}, StickOverrides{},
                                                motion_threshold);
    }

    return std::make_unique<Common::Input::InputDevice>();
}

AnyOutputFactory::AnyOutputFactory(std::shared_ptr<AnyDeviceProvider> provider_)
    : provider{std::move(provider_)} {}

std::unique_ptr<Common::Input::OutputDevice> AnyOutputFactory::Create(
    const Common::ParamPackage& params) {
    return std::make_unique<AnyOutputDevice>(provider, ResolveConfiguredOutputSide(params));
}

} // namespace InputCommon
