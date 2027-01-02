// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <numbers>
#include <string>
#include <utility>

#include "common/common_types.h"
#include "input_common/helpers/motion_from_buttons.h"

namespace InputCommon {

namespace {

constexpr std::int64_t kMinDtUs = 1'000;
constexpr std::int64_t kMaxDtUs = 50'000;
constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;
constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;

constexpr Common::Input::AnalogProperties kMotionProperties{
    .deadzone = 0.0f,
    .range = 1.0f,
    .threshold = 0.007f,
    .offset = 0.0f,
    .inverted = false,
    .toggle = false,
};

Common::Input::AnalogStatus MakeAnalog(float value) {
    return Common::Input::AnalogStatus{
        .value = value,
        .raw_value = value,
        .properties = kMotionProperties,
    };
}

struct ExtractedButton {
    bool valid{};
    bool value{};
    bool inverted{};
    bool toggle{};
};

ExtractedButton ExtractButtonState(const Common::Input::CallbackStatus& callback) {
    switch (callback.type) {
    case Common::Input::InputType::Button:
        return {
            .valid = true,
            .value = callback.button_status.value,
            .inverted = callback.button_status.inverted,
            .toggle = callback.button_status.toggle,
        };
    case Common::Input::InputType::Analog: {
        const auto& properties = callback.analog_status.properties;
        float value = (callback.analog_status.raw_value + properties.offset) * properties.range;
        if (properties.inverted) {
            value = -value;
        }
        return {
            .valid = true,
            .value = value > properties.threshold,
            .inverted = properties.inverted_button,
            .toggle = properties.toggle,
        };
    }
    case Common::Input::InputType::Trigger:
        return {
            .valid = true,
            .value = callback.trigger_status.pressed.value,
            .inverted = callback.trigger_status.pressed.inverted,
            .toggle = callback.trigger_status.pressed.toggle,
        };
    case Common::Input::InputType::Motion:
        return {
            .valid = true,
            .value = std::abs(callback.motion_status.gyro.x.raw_value) > 1.0f,
            .inverted = false,
            .toggle = false,
        };
    default:
        return {};
    }
}

float SanitizeTiltAngle(float angle_deg) {
    if (!std::isfinite(angle_deg)) {
        return MotionFromButton::DefaultTiltAngleDegrees;
    }
    return std::clamp(angle_deg, MotionFromButton::MinTiltAngleDegrees,
                      MotionFromButton::MaxTiltAngleDegrees);
}

float SanitizeTiltSpeed(float speed_deg_per_sec) {
    if (!std::isfinite(speed_deg_per_sec)) {
        return MotionFromButton::DefaultTiltSpeedDegreesPerSec;
    }
    return std::clamp(speed_deg_per_sec, MotionFromButton::MinTiltSpeedDegreesPerSec,
                      MotionFromButton::MaxTiltSpeedDegreesPerSec);
}

class MotionFromButtonDevice final : public Common::Input::InputDevice {
public:
    using Button = std::unique_ptr<Common::Input::InputDevice>;

    MotionFromButtonDevice(Button up_, Button down_, Button left_, Button right_, Button updater_,
                           float tilt_angle_deg, float tilt_speed_deg_per_sec)
        : max_tilt_rad{SanitizeTiltAngle(tilt_angle_deg) * kDegToRad},
          tilt_speed_rad{SanitizeTiltSpeed(tilt_speed_deg_per_sec) * kDegToRad},
          last_update{std::chrono::steady_clock::now()}, up{std::move(up_)},
          down{std::move(down_)}, left{std::move(left_)}, right{std::move(right_)},
          updater{std::move(updater_)} {
        up->SetCallback({
            .on_change =
                [this](const Common::Input::CallbackStatus& input_status) {
                    UpdateDirection(input_status, up_status);
                },
        });
        down->SetCallback({
            .on_change =
                [this](const Common::Input::CallbackStatus& input_status) {
                    UpdateDirection(input_status, down_status);
                },
        });
        left->SetCallback({
            .on_change =
                [this](const Common::Input::CallbackStatus& input_status) {
                    UpdateDirection(input_status, left_status);
                },
        });
        right->SetCallback({
            .on_change =
                [this](const Common::Input::CallbackStatus& input_status) {
                    UpdateDirection(input_status, right_status);
                },
        });
        // Sync InputFromButton::last_button_value with UpdateEngine's current cycle before
        // attaching the callback so the first PumpEvents() call always ticks.
        updater->ForceUpdate();
        updater->SetCallback({
            .on_change = [this](const Common::Input::CallbackStatus&) { EmitUpdate(); },
        });
        up->ForceUpdate();
        down->ForceUpdate();
        left->ForceUpdate();
        right->ForceUpdate();
    }

    void ForceUpdate() override {
        up->ForceUpdate();
        down->ForceUpdate();
        left->ForceUpdate();
        right->ForceUpdate();
        EmitUpdate();
    }

private:
    void UpdateDirection(const Common::Input::CallbackStatus& input_status,
                         Common::Input::ButtonStatus& state) {
        const ExtractedButton extracted = ExtractButtonState(input_status);
        if (!extracted.valid) {
            return;
        }
        std::scoped_lock lock{state_mutex};
        const bool new_button_value = extracted.inverted ? !extracted.value : extracted.value;
        state.toggle = extracted.toggle;

        if (!state.toggle) {
            state.locked = false;
            state.value = new_button_value;
        } else {
            if (new_button_value && !state.locked) {
                state.locked = true;
                state.value = !state.value;
            }
            if (!new_button_value && state.locked) {
                state.locked = false;
            }
        }
    }

    void EmitUpdate() {
        Common::Input::CallbackStatus status{
            .type = Common::Input::InputType::Motion,
        };
        {
            std::scoped_lock lock{state_mutex};
            const auto now = std::chrono::steady_clock::now();
            const auto elapsed_us =
                std::chrono::duration_cast<std::chrono::microseconds>(now - last_update).count();
            last_update = now;

            const u64 dt_us = static_cast<u64>(std::clamp(elapsed_us, kMinDtUs, kMaxDtUs));
            const float dt_seconds = static_cast<float>(dt_us) / 1'000'000.0f;

            const bool pitch_up = up_status.value && !down_status.value;
            const bool pitch_down = down_status.value && !up_status.value;
            const float target_pitch = pitch_up ? max_tilt_rad : (pitch_down ? -max_tilt_rad : 0.0f);

            const bool roll_right = right_status.value && !left_status.value;
            const bool roll_left = left_status.value && !right_status.value;
            const float target_roll = roll_right ? max_tilt_rad : (roll_left ? -max_tilt_rad : 0.0f);

            const float max_step = tilt_speed_rad * dt_seconds;
            const float next_pitch =
                std::clamp(target_pitch, current_pitch - max_step, current_pitch + max_step);
            const float next_roll =
                std::clamp(target_roll, current_roll - max_step, current_roll + max_step);

            const float prev_pitch = current_pitch;
            const float d_pitch = (next_pitch - prev_pitch) / dt_seconds;
            const float d_roll = (next_roll - current_roll) / dt_seconds;

            current_pitch = next_pitch;
            current_roll = next_roll;

            const float mid_pitch = 0.5f * (prev_pitch + next_pitch);
            const float sin_mid_pitch = std::sin(mid_pitch);
            const float cos_mid_pitch = std::cos(mid_pitch);

            const float sin_pitch = std::sin(current_pitch);
            const float cos_pitch = std::cos(current_pitch);
            const float sin_roll = std::sin(current_roll);
            const float cos_roll = std::cos(current_roll);

            // Unit-length 1G gravity vector matching sdl_driver.cpp and MotionInput coordinates:
            // rest (0, 0, -1), forward accel_y > 0, right accel_x > 0.
            const float accel_x = sin_roll;
            const float accel_y = sin_pitch * cos_roll;
            const float accel_z = -cos_pitch * cos_roll;

            // Body-frame angular velocity in turns/sec matching MotionInput::UpdateOrientation.
            const float gyro_x = -d_pitch / kTwoPi;
            const float gyro_y = (d_roll * cos_mid_pitch) / kTwoPi;
            const float gyro_z = (d_roll * sin_mid_pitch) / kTwoPi;

            status.motion_status = {
                .gyro =
                    {
                        .x = MakeAnalog(gyro_x),
                        .y = MakeAnalog(gyro_y),
                        .z = MakeAnalog(gyro_z),
                    },
                .accel =
                    {
                        .x = MakeAnalog(accel_x),
                        .y = MakeAnalog(accel_y),
                        .z = MakeAnalog(accel_z),
                    },
                .delta_timestamp = dt_us,
                .force_update = false,
            };
        }
        TriggerOnChange(status);
    }

    // Declared before child input devices so callbacks stop before state is destroyed.
    std::mutex state_mutex;
    float max_tilt_rad{};
    float tilt_speed_rad{};
    float current_pitch{};
    float current_roll{};
    Common::Input::ButtonStatus up_status{};
    Common::Input::ButtonStatus down_status{};
    Common::Input::ButtonStatus left_status{};
    Common::Input::ButtonStatus right_status{};
    std::chrono::steady_clock::time_point last_update{};

    Button up;
    Button down;
    Button left;
    Button right;
    Button updater;
};

} // namespace

std::unique_ptr<Common::Input::InputDevice> MotionFromButton::Create(
    const Common::ParamPackage& params) {
    const std::string null_engine = Common::ParamPackage{{"engine", "null"}}.Serialize();
    auto up = Common::Input::CreateInputDeviceFromString(params.Get("up", null_engine));
    auto down = Common::Input::CreateInputDeviceFromString(params.Get("down", null_engine));
    auto left = Common::Input::CreateInputDeviceFromString(params.Get("left", null_engine));
    auto right = Common::Input::CreateInputDeviceFromString(params.Get("right", null_engine));
    auto updater = Common::Input::CreateInputDeviceFromString("engine:updater,button:0");
    const float tilt_angle = params.Get("tilt_angle", DefaultTiltAngleDegrees);
    const float tilt_speed = params.Get("tilt_speed", DefaultTiltSpeedDegreesPerSec);
    return std::make_unique<MotionFromButtonDevice>(std::move(up), std::move(down),
                                                    std::move(left), std::move(right),
                                                    std::move(updater), tilt_angle, tilt_speed);
}

} // namespace InputCommon
