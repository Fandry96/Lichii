// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cmath>
#include <memory>
#include <numbers>
#include <string>
#include <thread>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/frontend/motion_input.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/helpers/motion_from_buttons.h"
#include "input_common/input_engine.h"
#include "input_common/input_poller.h"
#include "input_common/main.h"

namespace {

constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;
constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
constexpr float kTolerance = 1.0e-4f;

constexpr int kKeyUp = 'W';
constexpr int kKeyDown = 'S';
constexpr int kKeyLeft = 'A';
constexpr int kKeyRight = 'D';

struct ScopedInput {
    InputCommon::InputSubsystem input;
    ScopedInput() {
        input.Initialize();
    }
    ~ScopedInput() {
        input.Shutdown();
    }
};

Common::ParamPackage MakeMotionParam(float tilt_angle_deg = 45.0f,
                                     float tilt_speed_deg_per_sec = 180.0f,
                                     bool invert_up = false, bool toggle_up = false) {
    Common::ParamPackage up_param{InputCommon::GenerateKeyboardParam(kKeyUp)};
    up_param.Set("inverted", invert_up);
    up_param.Set("toggle", toggle_up);

    return Common::ParamPackage{
        {"engine", "motion_from_button"},
        {"up", up_param.Serialize()},
        {"down", InputCommon::GenerateKeyboardParam(kKeyDown)},
        {"left", InputCommon::GenerateKeyboardParam(kKeyLeft)},
        {"right", InputCommon::GenerateKeyboardParam(kKeyRight)},
        {"tilt_angle", std::to_string(tilt_angle_deg)},
        {"tilt_speed", std::to_string(tilt_speed_deg_per_sec)},
    };
}

float AccelLength(const Common::Input::MotionStatus& status) {
    const float ax = status.accel.x.value;
    const float ay = status.accel.y.value;
    const float az = status.accel.z.value;
    return std::sqrt(ax * ax + ay * ay + az * az);
}

Common::Input::MotionStatus Tick(InputCommon::InputSubsystem& input,
                                 const Common::Input::MotionStatus& last_status, int& count,
                                 std::chrono::milliseconds delay = std::chrono::milliseconds{20}) {
    const int before = count;
    std::this_thread::sleep_for(delay);
    input.PumpEvents();
    REQUIRE(count == before + 1);
    return last_status;
}

} // namespace

TEST_CASE("MotionFromButton rest state emits flat 1G gravity and zero gyro",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    auto device = Common::Input::CreateInputDevice(MakeMotionParam());
    REQUIRE(device != nullptr);

    Common::Input::MotionStatus last{};
    int count = 0;
    device->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                REQUIRE(cb.type == Common::Input::InputType::Motion);
                last = cb.motion_status;
                ++count;
            },
    });

    const auto status = Tick(scoped.input, last, count);
    REQUIRE(status.delta_timestamp >= 1000);
    REQUIRE(status.delta_timestamp <= 50000);
    REQUIRE(status.accel.x.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.accel.y.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-1.0f).margin(kTolerance));
    REQUIRE(status.accel.z.raw_value == Catch::Approx(-1.0f).margin(kTolerance));
    REQUIRE(status.gyro.x.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.gyro.y.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.gyro.z.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.gyro.x.properties.threshold == Catch::Approx(0.007f).margin(1.0e-6f));

    Core::HID::MotionInput motion_input;
    motion_input.SetAcceleration({status.accel.x.value, status.accel.y.value, status.accel.z.value});
    motion_input.SetGyroscope({status.gyro.x.value, status.gyro.y.value, status.gyro.z.value});
    motion_input.UpdateOrientation(status.delta_timestamp);
    REQUIRE_FALSE(motion_input.IsMoving(Core::HID::MotionInput::IsAtRestStandard));
}

TEST_CASE("MotionFromButton forward and backward tilt ramp, settle, and return cleanly",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    constexpr float angle_deg = 45.0f;
    constexpr float speed_deg_s = 720.0f;
    constexpr float max_rad = angle_deg * kDegToRad;
    constexpr float speed_rad = speed_deg_s * kDegToRad;
    auto device = Common::Input::CreateInputDevice(MakeMotionParam(angle_deg, speed_deg_s));

    Common::Input::MotionStatus last{};
    int count = 0;
    device->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                last = cb.motion_status;
                ++count;
            },
    });

    auto* kb = scoped.input.GetKeyboard();
    REQUIRE(kb != nullptr);

    // Ramp forward (up) until settled.
    kb->PressKey(kKeyUp);
    float expected_pitch = 0.0f;
    bool saw_forward_gyro = false;
    Common::Input::MotionStatus status{};
    for (int i = 0; i < 6; ++i) {
        status = Tick(scoped.input, last, count);
        const float dt = static_cast<float>(status.delta_timestamp) / 1'000'000.0f;
        const float next_pitch = std::min(expected_pitch + speed_rad * dt, max_rad);
        const float d_pitch = (next_pitch - expected_pitch) / dt;
        expected_pitch = next_pitch;

        if (d_pitch > 0.1f) {
            saw_forward_gyro = true;
            REQUIRE(status.gyro.x.value < 0.0f);
        }
        REQUIRE(status.accel.x.value == Catch::Approx(0.0f).margin(kTolerance));
        REQUIRE(status.accel.y.value == Catch::Approx(std::sin(expected_pitch)).margin(kTolerance));
        REQUIRE(status.accel.z.value == Catch::Approx(-std::cos(expected_pitch)).margin(kTolerance));
        REQUIRE(status.gyro.x.value == Catch::Approx(-d_pitch / kTwoPi).margin(kTolerance));
        REQUIRE(status.gyro.y.value == Catch::Approx(0.0f).margin(kTolerance));
        REQUIRE(status.gyro.z.value == Catch::Approx(0.0f).margin(kTolerance));
    }
    REQUIRE(saw_forward_gyro);
    REQUIRE(expected_pitch == Catch::Approx(max_rad).margin(kTolerance));
    REQUIRE(status.accel.y.value == Catch::Approx(std::sin(max_rad)).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-std::cos(max_rad)).margin(kTolerance));
    REQUIRE(status.gyro.x.value == Catch::Approx(0.0f).margin(kTolerance));

    // Release and verify return to rest.
    kb->ReleaseKey(kKeyUp);
    bool saw_return_gyro = false;
    for (int i = 0; i < 6; ++i) {
        status = Tick(scoped.input, last, count);
        if (status.gyro.x.value > 0.0f) {
            saw_return_gyro = true;
        }
    }
    REQUIRE(saw_return_gyro);
    REQUIRE(status.accel.y.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-1.0f).margin(kTolerance));
    REQUIRE(status.gyro.x.value == Catch::Approx(0.0f).margin(kTolerance));

    // Tilt backward (down).
    kb->PressKey(kKeyDown);
    for (int i = 0; i < 6; ++i) {
        status = Tick(scoped.input, last, count);
    }
    kb->ReleaseKey(kKeyDown);
    REQUIRE(status.accel.y.value == Catch::Approx(-std::sin(max_rad)).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-std::cos(max_rad)).margin(kTolerance));
    REQUIRE(status.gyro.x.value == Catch::Approx(0.0f).margin(kTolerance));
}

TEST_CASE("MotionFromButton left and right tilt produce exact accel_x and gyro_y",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    constexpr float angle_deg = 30.0f;
    constexpr float speed_deg_s = 720.0f;
    constexpr float max_rad = angle_deg * kDegToRad;
    auto device = Common::Input::CreateInputDevice(MakeMotionParam(angle_deg, speed_deg_s));

    Common::Input::MotionStatus last{};
    int count = 0;
    device->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                last = cb.motion_status;
                ++count;
            },
    });

    auto* kb = scoped.input.GetKeyboard();
    kb->PressKey(kKeyRight);
    bool saw_right_gyro = false;
    Common::Input::MotionStatus status{};
    for (int i = 0; i < 6; ++i) {
        status = Tick(scoped.input, last, count);
        if (status.gyro.y.value > 0.0f) {
            saw_right_gyro = true;
        }
    }
    REQUIRE(saw_right_gyro);
    REQUIRE(status.accel.x.value == Catch::Approx(std::sin(max_rad)).margin(kTolerance));
    REQUIRE(status.accel.y.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-std::cos(max_rad)).margin(kTolerance));

    kb->ReleaseKey(kKeyRight);
    for (int i = 0; i < 6; ++i) {
        status = Tick(scoped.input, last, count);
    }
    REQUIRE(status.accel.x.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-1.0f).margin(kTolerance));

    kb->PressKey(kKeyLeft);
    bool saw_left_gyro = false;
    for (int i = 0; i < 6; ++i) {
        status = Tick(scoped.input, last, count);
        if (status.gyro.y.value < 0.0f) {
            saw_left_gyro = true;
        }
    }
    kb->ReleaseKey(kKeyLeft);
    REQUIRE(saw_left_gyro);
    REQUIRE(status.accel.x.value == Catch::Approx(-std::sin(max_rad)).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-std::cos(max_rad)).margin(kTolerance));
}

TEST_CASE("MotionFromButton opposing keys cancel and diagonal preserves unit gravity",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    auto device = Common::Input::CreateInputDevice(MakeMotionParam(60.0f, 720.0f));

    Common::Input::MotionStatus last{};
    int count = 0;
    device->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                last = cb.motion_status;
                ++count;
            },
    });

    auto* kb = scoped.input.GetKeyboard();
    kb->PressKey(kKeyUp);
    kb->PressKey(kKeyDown);
    kb->PressKey(kKeyLeft);
    kb->PressKey(kKeyRight);
    auto status = Tick(scoped.input, last, count);
    REQUIRE(status.accel.x.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.accel.y.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.accel.z.value == Catch::Approx(-1.0f).margin(kTolerance));
    REQUIRE(status.gyro.x.value == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(status.gyro.y.value == Catch::Approx(0.0f).margin(kTolerance));

    kb->ReleaseKey(kKeyDown);
    kb->ReleaseKey(kKeyLeft);
    for (int i = 0; i < 8; ++i) {
        status = Tick(scoped.input, last, count);
        REQUIRE(AccelLength(status) == Catch::Approx(1.0f).margin(kTolerance));
    }
    REQUIRE(status.accel.x.value > 0.5f);
    REQUIRE(status.accel.y.value > 0.3f);
    REQUIRE(status.accel.z.value < 0.0f);
    REQUIRE(AccelLength(status) == Catch::Approx(1.0f).margin(kTolerance));

    kb->ReleaseKey(kKeyUp);
    kb->ReleaseKey(kKeyRight);
}

TEST_CASE("MotionFromButton clamps out-of-range params and respects inverted/toggle flags",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;

    auto* kb = scoped.input.GetKeyboard();
    REQUIRE(kb != nullptr);

    // Clamping high tilt_angle (>85 -> 85) and low tilt_speed (<15 -> 15).
    {
        auto clamped_device = Common::Input::CreateInputDevice(MakeMotionParam(120.0f, 1.0f));
        Common::Input::MotionStatus last{};
        int count = 0;
        clamped_device->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& cb) {
                    last = cb.motion_status;
                    ++count;
                },
        });
        kb->PressKey(kKeyUp);
        const auto slow_status = Tick(scoped.input, last, count);
        const float expected_min_gyro =
            -(InputCommon::MotionFromButton::MinTiltSpeedDegreesPerSec * kDegToRad) / kTwoPi;
        REQUIRE(slow_status.gyro.x.value == Catch::Approx(expected_min_gyro).margin(kTolerance));
        kb->ReleaseKey(kKeyUp);
    }

    // Inverted up button tilts immediately without key held.
    {
        auto inverted_device =
            Common::Input::CreateInputDevice(MakeMotionParam(85.0f, 720.0f, true, false));
        Common::Input::MotionStatus last{};
        int count = 0;
        inverted_device->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& cb) {
                    last = cb.motion_status;
                    ++count;
                },
        });
        Common::Input::MotionStatus inv_status{};
        for (int i = 0; i < 8; ++i) {
            inv_status = Tick(scoped.input, last, count);
        }
        REQUIRE(inv_status.accel.y.value ==
                Catch::Approx(std::sin(85.0f * kDegToRad)).margin(kTolerance));
        REQUIRE(inv_status.accel.z.value ==
                Catch::Approx(-std::cos(85.0f * kDegToRad)).margin(kTolerance));
    }

    // Toggle up button latches on press and releases on second press.
    {
        auto toggle_device =
            Common::Input::CreateInputDevice(MakeMotionParam(45.0f, 720.0f, false, true));
        Common::Input::MotionStatus last{};
        int count = 0;
        toggle_device->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& cb) {
                    last = cb.motion_status;
                    ++count;
                },
        });
        kb->PressKey(kKeyUp);
        (void)Tick(scoped.input, last, count);
        kb->ReleaseKey(kKeyUp);
        Common::Input::MotionStatus tog_status{};
        for (int i = 0; i < 6; ++i) {
            tog_status = Tick(scoped.input, last, count);
        }
        REQUIRE(tog_status.accel.y.value ==
                Catch::Approx(std::sin(45.0f * kDegToRad)).margin(kTolerance));

        kb->PressKey(kKeyUp);
        (void)Tick(scoped.input, last, count);
        kb->ReleaseKey(kKeyUp);
        for (int i = 0; i < 6; ++i) {
            tog_status = Tick(scoped.input, last, count);
        }
        REQUIRE(tog_status.accel.y.value == Catch::Approx(0.0f).margin(kTolerance));
        REQUIRE(tog_status.accel.z.value == Catch::Approx(-1.0f).margin(kTolerance));
    }
}

TEST_CASE("MotionFromButton integrates end-to-end through EmulatedController",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    const auto saved_player = Settings::values.players.GetValue()[0];
    SCOPE_EXIT {
        Settings::values.players.GetValue()[0] = saved_player;
    };

    auto& player = Settings::values.players.GetValue()[0];
    player.connected = true;
    player.controller_type = Settings::ControllerType::ProController;
    player.motions[Settings::NativeMotion::MotionLeft] = MakeMotionParam(45.0f, 720.0f).Serialize();

    Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
    controller.ReloadFromSettings();

    auto* kb = scoped.input.GetKeyboard();
    REQUIRE(kb != nullptr);
    kb->PressKey(kKeyUp);
    for (int i = 0; i < 8; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        scoped.input.PumpEvents();
    }
    const auto motion_left = controller.GetMotionValues()[Settings::NativeMotion::MotionLeft];
    const auto tilted = motion_left.emulated.GetAcceleration();
    INFO("motion param: " << controller.GetMotionParam(Settings::NativeMotion::MotionLeft).Serialize());
    INFO("raw dt=" << motion_left.raw_status.delta_timestamp
         << " accel=(" << motion_left.raw_status.accel.x.value << ","
         << motion_left.raw_status.accel.y.value << ","
         << motion_left.raw_status.accel.z.value << ")");
    REQUIRE(tilted[1] == Catch::Approx(std::sin(45.0f * kDegToRad)).margin(kTolerance));
    REQUIRE(tilted[2] == Catch::Approx(-std::cos(45.0f * kDegToRad)).margin(kTolerance));

    kb->ReleaseKey(kKeyUp);
    for (int i = 0; i < 8; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        scoped.input.PumpEvents();
    }
    const auto restored =
        controller.GetMotionValues()[Settings::NativeMotion::MotionLeft].emulated.GetAcceleration();
    REQUIRE(restored[1] == Catch::Approx(0.0f).margin(kTolerance));
    REQUIRE(restored[2] == Catch::Approx(-1.0f).margin(kTolerance));
}

namespace {

class MockButtonDevice final : public Common::Input::InputDevice {
public:
    void Emit(const Common::Input::CallbackStatus& status) {
        TriggerOnChange(status);
    }
};

class MockButtonFactory final : public Common::Input::Factory<Common::Input::InputDevice> {
public:
    std::unique_ptr<Common::Input::InputDevice> Create(const Common::ParamPackage&) override {
        auto dev = std::make_unique<MockButtonDevice>();
        last_created = dev.get();
        return dev;
    }
    MockButtonDevice* last_created{};
};

} // namespace

TEST_CASE("MotionFromButton sanitizes NaN and Inf tilt parameters to defaults",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    const auto default_speed_gyro =
        -(InputCommon::MotionFromButton::DefaultTiltSpeedDegreesPerSec * kDegToRad) / kTwoPi;
    const auto default_max_rad =
        InputCommon::MotionFromButton::DefaultTiltAngleDegrees * kDegToRad;

    for (const char* bad_value : {"nan", "inf", "-inf"}) {
        Common::ParamPackage param{
            {"engine", "motion_from_button"},
            {"up", InputCommon::GenerateKeyboardParam(kKeyUp)},
            {"tilt_angle", bad_value},
            {"tilt_speed", bad_value},
        };
        auto device = Common::Input::CreateInputDevice(param);
        Common::Input::MotionStatus last{};
        int count = 0;
        device->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& cb) {
                    last = cb.motion_status;
                    ++count;
                },
        });

        auto* kb = scoped.input.GetKeyboard();
        kb->PressKey(kKeyUp);
        const auto ramp_status = Tick(scoped.input, last, count);
        REQUIRE(std::isfinite(ramp_status.accel.x.value));
        REQUIRE(std::isfinite(ramp_status.accel.y.value));
        REQUIRE(std::isfinite(ramp_status.accel.z.value));
        REQUIRE(std::isfinite(ramp_status.gyro.x.value));
        REQUIRE(ramp_status.gyro.x.value == Catch::Approx(default_speed_gyro).margin(kTolerance));

        Common::Input::MotionStatus settled = ramp_status;
        for (int i = 0; i < 16; ++i) {
            settled = Tick(scoped.input, last, count);
        }
        kb->ReleaseKey(kKeyUp);
        REQUIRE(settled.accel.y.value == Catch::Approx(std::sin(default_max_rad)).margin(kTolerance));
        REQUIRE(settled.accel.z.value == Catch::Approx(-std::cos(default_max_rad)).margin(kTolerance));
        REQUIRE(settled.gyro.x.value == Catch::Approx(0.0f).margin(kTolerance));
    }
}

TEST_CASE("MotionFromButton accepts Analog, Trigger, and Motion directional callbacks",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    auto up_factory = std::make_shared<MockButtonFactory>();
    auto down_factory = std::make_shared<MockButtonFactory>();
    auto left_factory = std::make_shared<MockButtonFactory>();
    auto right_factory = std::make_shared<MockButtonFactory>();
    Common::Input::RegisterInputFactory("mock_mfb_up", up_factory);
    Common::Input::RegisterInputFactory("mock_mfb_down", down_factory);
    Common::Input::RegisterInputFactory("mock_mfb_left", left_factory);
    Common::Input::RegisterInputFactory("mock_mfb_right", right_factory);
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory("mock_mfb_up");
        Common::Input::UnregisterInputFactory("mock_mfb_down");
        Common::Input::UnregisterInputFactory("mock_mfb_left");
        Common::Input::UnregisterInputFactory("mock_mfb_right");
    };

    auto mfb = Common::Input::CreateInputDevice(Common::ParamPackage{
        {"engine", "motion_from_button"},
        {"up", Common::ParamPackage{{"engine", "mock_mfb_up"}}.Serialize()},
        {"down", Common::ParamPackage{{"engine", "mock_mfb_down"}}.Serialize()},
        {"left", Common::ParamPackage{{"engine", "mock_mfb_left"}}.Serialize()},
        {"right", Common::ParamPackage{{"engine", "mock_mfb_right"}}.Serialize()},
        {"tilt_angle", "45"},
        {"tilt_speed", "720"},
    });
    REQUIRE(up_factory->last_created != nullptr);
    REQUIRE(down_factory->last_created != nullptr);
    REQUIRE(left_factory->last_created != nullptr);
    REQUIRE(right_factory->last_created != nullptr);

    Common::Input::MotionStatus last{};
    int count = 0;
    mfb->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                last = cb.motion_status;
                ++count;
            },
    });

    // Analog below threshold stays at rest.
    up_factory->last_created->Emit({
        .type = Common::Input::InputType::Analog,
        .analog_status =
            {
                .raw_value = 0.2f,
                .properties = {.range = 1.0f, .threshold = 0.5f, .offset = 0.0f},
            },
    });
    REQUIRE(Tick(scoped.input, last, count).accel.y.value == Catch::Approx(0.0f).margin(kTolerance));

    // Analog above threshold drives up tilt.
    up_factory->last_created->Emit({
        .type = Common::Input::InputType::Analog,
        .analog_status =
            {
                .raw_value = 0.8f,
                .properties = {.range = 1.0f, .threshold = 0.5f, .offset = 0.0f},
            },
    });
    REQUIRE(Tick(scoped.input, last, count).accel.y.value > 0.0f);

    // Analog with inverted axis + inverted_button: raw -0.8 -> +0.8 > 0.5 (true) -> inverted_button (false).
    up_factory->last_created->Emit({
        .type = Common::Input::InputType::Analog,
        .analog_status =
            {
                .raw_value = -0.8f,
                .properties = {.range = 1.0f,
                               .threshold = 0.5f,
                               .offset = 0.0f,
                               .inverted = true,
                               .inverted_button = true},
            },
    });
    Common::Input::MotionStatus status{};
    for (int i = 0; i < 6; ++i) {
        status = Tick(scoped.input, last, count);
    }
    REQUIRE(status.accel.y.value == Catch::Approx(0.0f).margin(kTolerance));

    // Trigger pressed drives down tilt.
    down_factory->last_created->Emit({
        .type = Common::Input::InputType::Trigger,
        .trigger_status = {.pressed = {.value = true}},
    });
    REQUIRE(Tick(scoped.input, last, count).accel.y.value < 0.0f);
    down_factory->last_created->Emit({
        .type = Common::Input::InputType::Trigger,
        .trigger_status = {.pressed = {.value = false}},
    });

    // Motion callback with |gyro.x.raw_value| > 1.0f drives right tilt.
    right_factory->last_created->Emit({
        .type = Common::Input::InputType::Motion,
        .motion_status = {.gyro = {.x = {.raw_value = 1.5f}}},
    });
    REQUIRE(Tick(scoped.input, last, count).accel.x.value > 0.0f);
    right_factory->last_created->Emit({
        .type = Common::Input::InputType::Motion,
        .motion_status = {.gyro = {.x = {.raw_value = 0.5f}}},
    });
}

TEST_CASE("MotionFromButton combined pitch and roll emit exact body-frame gyro rates for AHRS",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    constexpr float angle_deg = 45.0f;
    constexpr float speed_deg_s = 720.0f;
    constexpr float max_rad = angle_deg * kDegToRad;
    constexpr float speed_rad = speed_deg_s * kDegToRad;
    auto device = Common::Input::CreateInputDevice(MakeMotionParam(angle_deg, speed_deg_s));

    Core::HID::MotionInput motion_input;
    Common::Input::MotionStatus last{};
    int count = 0;
    device->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                last = cb.motion_status;
                motion_input.SetAcceleration(
                    {last.accel.x.value, last.accel.y.value, last.accel.z.value});
                motion_input.SetGyroscope({last.gyro.x.value, last.gyro.y.value, last.gyro.z.value});
                motion_input.UpdateOrientation(last.delta_timestamp);
                ++count;
            },
    });

    auto* kb = scoped.input.GetKeyboard();
    // Hold up until settled at +45 deg pitch.
    kb->PressKey(kKeyUp);
    for (int i = 0; i < 8; ++i) {
        const auto s = Tick(scoped.input, last, count);
        REQUIRE(AccelLength(s) == Catch::Approx(1.0f).margin(kTolerance));
    }
    REQUIRE(last.accel.y.value == Catch::Approx(std::sin(max_rad)).margin(kTolerance));
    REQUIRE(last.gyro.z.value == Catch::Approx(0.0f).margin(kTolerance));

    // Now press right while holding up: rolling while pitched +45 deg must emit
    // gyro_y = (d_roll * cos(45)) / 2pi and gyro_z = +(d_roll * sin(45)) / 2pi.
    kb->PressKey(kKeyRight);
    bool saw_body_gyro_z = false;
    for (int i = 0; i < 8; ++i) {
        const auto s = Tick(scoped.input, last, count);
        REQUIRE(AccelLength(s) == Catch::Approx(1.0f).margin(kTolerance));
        // Only check exact plateau angular velocity on ticks where roll didn't clamp to max_rad.
        if (s.gyro.y.value > 0.05f && std::abs(s.accel.x.value) < std::sin(max_rad) - 1.0e-3f) {
            saw_body_gyro_z = true;
            const float expected_gy = (speed_rad * std::cos(max_rad)) / kTwoPi;
            const float expected_gz = (speed_rad * std::sin(max_rad)) / kTwoPi;
            REQUIRE(s.gyro.y.value == Catch::Approx(expected_gy).margin(kTolerance));
            REQUIRE(s.gyro.z.value == Catch::Approx(expected_gz).margin(kTolerance));
            REQUIRE(s.gyro.z.value > 0.0f);
        }
    }
    kb->ReleaseKey(kKeyUp);
    kb->ReleaseKey(kKeyRight);
    REQUIRE(saw_body_gyro_z);
    REQUIRE(motion_input.IsCalibrated(0.05f));
}

namespace {

class TestInputEngine final : public InputCommon::InputEngine {
public:
    explicit TestInputEngine(std::string engine_name) : InputEngine(std::move(engine_name)) {
        PreSetController(pad_id);
    }

    void SetTestAxis(int axis, f32 value) {
        SetAxis(pad_id, axis, value);
    }

    void SetTestButton(int button, bool value) {
        SetButton(pad_id, button, value);
    }

private:
    static constexpr PadIdentifier pad_id{
        .guid = Common::UUID{},
        .port = 0,
        .pad = 0,
    };
};

} // namespace

TEST_CASE("MotionFromButton initializes pre-held Analog and Trigger inputs and toggle is idempotent",
          "[input_common][motion_from_button]") {
    ScopedInput scoped;
    auto engine = std::make_shared<TestInputEngine>("test_mfb_engine");
    Common::Input::RegisterInputFactory("test_mfb_engine",
                                        std::make_shared<InputCommon::InputFactory>(engine));
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory("test_mfb_engine");
    };

    // Pre-hold analog axis 0 (up) and trigger button 1 / axis 1 (right) before creating device.
    engine->SetTestAxis(0, 0.9f);
    engine->SetTestButton(1, true);
    engine->SetTestAxis(1, 0.9f);

    const Common::ParamPackage analog_up{
        {"engine", "test_mfb_engine"},
        {"axis", "0"},
        {"threshold", "0.5"},
    };
    const Common::ParamPackage trigger_right{
        {"engine", "test_mfb_engine"},
        {"button", "1"},
        {"axis", "1"},
        {"threshold", "0.5"},
    };
    const Common::ParamPackage toggle_left{
        {"engine", "test_mfb_engine"},
        {"button", "2"},
        {"toggle", "1"},
    };

    auto device = Common::Input::CreateInputDevice(Common::ParamPackage{
        {"engine", "motion_from_button"},
        {"up", analog_up.Serialize()},
        {"right", trigger_right.Serialize()},
        {"tilt_angle", "45"},
        {"tilt_speed", "720"},
    });

    Common::Input::MotionStatus last{};
    int count = 0;
    device->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                last = cb.motion_status;
                ++count;
            },
    });

    // Both pre-held analog (up) and trigger (right) must take effect on the very first tick.
    const auto first = Tick(scoped.input, last, count);
    REQUIRE(first.accel.y.value > 0.0f);
    REQUIRE(first.accel.x.value > 0.0f);
    REQUIRE(AccelLength(first) == Catch::Approx(1.0f).margin(kTolerance));

    // Repeated ForceUpdate() on a held toggle button must NOT double-toggle it off.
    engine->SetTestButton(2, true);
    auto toggle_device = Common::Input::CreateInputDevice(Common::ParamPackage{
        {"engine", "motion_from_button"},
        {"left", toggle_left.Serialize()},
        {"tilt_angle", "45"},
        {"tilt_speed", "720"},
    });
    Common::Input::MotionStatus tog_last{};
    int tog_count = 0;
    toggle_device->SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus& cb) {
                tog_last = cb.motion_status;
                ++tog_count;
            },
    });
    toggle_device->ForceUpdate();
    toggle_device->ForceUpdate();
    toggle_device->ForceUpdate();
    REQUIRE(tog_last.accel.x.value < 0.0f);
}
