// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings_input.h"
#include "input_common/helpers/any_device.h"
#include "input_common/main.h"

namespace {

class MockInputDevice final : public Common::Input::InputDevice {
public:
    explicit MockInputDevice(std::string id_) : id{std::move(id_)} {}

    void Emit(const Common::Input::CallbackStatus& status) {
        if (status.type == Common::Input::InputType::Button) {
            std::scoped_lock lock{button_mutex};
            last_button = status.button_status;
            has_button = true;
        }
        TriggerOnChange(status);
    }

    std::optional<Common::Input::ButtonStatus> ReadButton() const override {
        std::scoped_lock lock{button_mutex};
        if (!has_button) {
            return std::nullopt;
        }
        return last_button;
    }

    std::string id;
    mutable std::mutex button_mutex;
    Common::Input::ButtonStatus last_button{};
    bool has_button{false};
};

class MockInputFactory final : public Common::Input::Factory<Common::Input::InputDevice> {
public:
    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override {
        const std::string id = params.Get("id", "");
        auto dev = std::make_unique<MockInputDevice>(id);
        {
            std::scoped_lock lock{mutex};
            live[id] = dev.get();
        }
        return dev;
    }

    void Emit(const std::string& id, const Common::Input::CallbackStatus& status) {
        MockInputDevice* dev = nullptr;
        {
            std::scoped_lock lock{mutex};
            if (const auto it = live.find(id); it != live.end()) {
                dev = it->second;
            }
        }
        REQUIRE(dev != nullptr);
        dev->Emit(status);
    }

    bool HasLive(const std::string& id) const {
        std::scoped_lock lock{mutex};
        return live.contains(id);
    }

    void ClearLive() {
        std::scoped_lock lock{mutex};
        live.clear();
    }

private:
    mutable std::mutex mutex;
    std::unordered_map<std::string, MockInputDevice*> live;
};

class MockOutputDevice final : public Common::Input::OutputDevice {
public:
    MockOutputDevice(bool vibration_enabled_, int& led_calls_, int& vib_calls_)
        : vibration_enabled{vibration_enabled_}, led_calls{led_calls_}, vib_calls{vib_calls_} {}

    Common::Input::DriverResult SetLED(const Common::Input::LedStatus&) override {
        ++led_calls;
        return Common::Input::DriverResult::Success;
    }

    Common::Input::DriverResult SetVibration(const Common::Input::VibrationStatus&) override {
        ++vib_calls;
        return Common::Input::DriverResult::Success;
    }

    bool IsVibrationEnabled() override {
        return vibration_enabled;
    }

private:
    bool vibration_enabled;
    int& led_calls;
    int& vib_calls;
};

class MockOutputFactory final : public Common::Input::Factory<Common::Input::OutputDevice> {
public:
    std::unique_ptr<Common::Input::OutputDevice> Create(
        const Common::ParamPackage& params) override {
        const bool vib = params.Get("vib", true);
        return std::make_unique<MockOutputDevice>(vib, led_calls, vib_calls);
    }

    int led_calls{0};
    int vib_calls{0};
};

} // namespace

TEST_CASE("AnyInputFactory combines fallback and multiple controllers and handles hot-plug",
          "[input_common][any_device]") {
    constexpr const char* MockEngine = "mock_any_test";
    constexpr const char* TestAnyEngine = "any_test_factory";

    auto mock_in = std::make_shared<MockInputFactory>();
    auto mock_out = std::make_shared<MockOutputFactory>();
    Common::Input::RegisterInputFactory(MockEngine, mock_in);
    Common::Input::RegisterOutputFactory(MockEngine, mock_out);

    std::vector<Common::ParamPackage> active_controllers = {
        Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad1"}, {"vib", "1"}},
        Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad2"}, {"vib", "0"}},
    };

    auto provider = std::make_shared<InputCommon::AnyDeviceProvider>();
    provider->get_devices = [&] {
        std::vector<Common::ParamPackage> list;
        list.emplace_back(Common::ParamPackage{{"display", "Any"}, {"engine", "any"}});
        for (const auto& c : active_controllers) {
            list.push_back(c);
        }
        return list;
    };
    provider->is_controller = [&](const Common::ParamPackage& p) {
        return p.Get("engine", "") == MockEngine;
    };
    provider->get_button_mapping = [&](const Common::ParamPackage& dev) {
        InputCommon::ButtonMapping map;
        const std::string guid = dev.Get("guid", "");
        map[Settings::NativeButton::A] =
            Common::ParamPackage{{"engine", MockEngine}, {"id", guid + "_a"}};
        map[Settings::NativeButton::ZL] =
            Common::ParamPackage{{"engine", MockEngine}, {"id", guid + "_zl"}};
        return map;
    };
    provider->get_analog_mapping = [&](const Common::ParamPackage& dev) {
        InputCommon::AnalogMapping map;
        const std::string guid = dev.Get("guid", "");
        map[Settings::NativeAnalog::LStick] =
            Common::ParamPackage{{"engine", MockEngine}, {"id", guid + "_lstick"}};
        return map;
    };
    provider->get_motion_mapping = [&](const Common::ParamPackage& dev) {
        InputCommon::MotionMapping map;
        const std::string guid = dev.Get("guid", "");
        map[Settings::NativeMotion::MotionLeft] =
            Common::ParamPackage{{"engine", MockEngine}, {"id", guid + "_motion"}};
        return map;
    };

    Common::Input::RegisterInputFactory(TestAnyEngine,
                                        std::make_shared<InputCommon::AnyInputFactory>(provider));
    Common::Input::RegisterOutputFactory(TestAnyEngine,
                                         std::make_shared<InputCommon::AnyOutputFactory>(provider));
    SCOPE_EXIT {
        provider->Invalidate();
        Common::Input::UnregisterInputFactory(TestAnyEngine);
        Common::Input::UnregisterOutputFactory(TestAnyEngine);
        Common::Input::UnregisterInputFactory(MockEngine);
        Common::Input::UnregisterOutputFactory(MockEngine);
    };

    SECTION("Button OR-combines fallback and connected controllers") {
        const std::string fallback =
            Common::ParamPackage{{"engine", MockEngine}, {"id", "kb_a"}}.Serialize();
        auto btn = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
            {"fallback", fallback},
        });
        REQUIRE(btn);

        std::vector<bool> observed;
        btn->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& status) {
                    REQUIRE(status.type == Common::Input::InputType::Button);
                    observed.push_back(status.button_status.value);
                },
        });

        const auto press = [&](const std::string& id, bool value) {
            mock_in->Emit(id, Common::Input::CallbackStatus{
                                  .type = Common::Input::InputType::Button,
                                  .button_status = {.value = value},
                              });
        };

        // Pad 1 press -> true
        press("pad1_a", true);
        REQUIRE(observed.size() == 1);
        CHECK(observed.back() == true);
        CHECK(btn->ReadButton().value().value == true);

        // Pad 2 press while pad 1 held -> still true, no duplicate edge
        press("pad2_a", true);
        CHECK(observed.size() == 1);

        // Pad 1 release while pad 2 still held -> stays true
        press("pad1_a", false);
        CHECK(observed.size() == 1);
        CHECK(btn->ReadButton().value().value == true);

        // Pad 2 release -> transitions to false
        press("pad2_a", false);
        REQUIRE(observed.size() == 2);
        CHECK(observed.back() == false);
        CHECK(btn->ReadButton().value().value == false);

        // Fallback (keyboard) press and release also work
        press("kb_a", true);
        REQUIRE(observed.size() == 3);
        CHECK(observed.back() == true);
        press("kb_a", false);
        REQUIRE(observed.size() == 4);
        CHECK(observed.back() == false);
    }

    SECTION("Analog trigger axis mapped to button respects deadzone and threshold") {
        auto zl = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::ZL)},
        });
        REQUIRE(zl);

        bool latest = false;
        int edges = 0;
        zl->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& status) {
                    latest = status.button_status.value;
                    ++edges;
                },
        });

        const auto emit_axis = [&](float raw) {
            Common::Input::CallbackStatus cb{};
            cb.type = Common::Input::InputType::Analog;
            cb.analog_status.raw_value = raw;
            cb.analog_status.properties.threshold = 0.5f;
            cb.analog_status.properties.range = 1.0f;
            cb.analog_status.properties.deadzone = 0.1f;
            mock_in->Emit("pad1_zl", cb);
        };

        emit_axis(0.2f);
        CHECK(edges == 0);
        CHECK_FALSE(latest);

        emit_axis(0.85f);
        CHECK(edges == 1);
        CHECK(latest);

        emit_axis(0.0f);
        CHECK(edges == 2);
        CHECK_FALSE(latest);
    }

    SECTION("Stick selects the actively deflected controller over a centered or drifting one") {
        auto stick = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"analog", std::to_string(Settings::NativeAnalog::LStick)},
        });
        REQUIRE(stick);

        Common::Input::StickStatus latest{};
        stick->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& status) {
                    REQUIRE(status.type == Common::Input::InputType::Stick);
                    latest = status.stick_status;
                },
        });

        const auto emit_stick = [&](const std::string& id, float x, float y, float deadzone) {
            Common::Input::CallbackStatus cb{};
            cb.type = Common::Input::InputType::Stick;
            cb.stick_status.x.raw_value = x;
            cb.stick_status.y.raw_value = y;
            cb.stick_status.x.properties.deadzone = deadzone;
            cb.stick_status.y.properties.deadzone = deadzone;
            mock_in->Emit(id, cb);
        };

        emit_stick("pad2_lstick", 0.9f, -0.4f, 0.15f);
        CHECK(latest.x.raw_value == 0.9f);
        CHECK(latest.y.raw_value == -0.4f);

        // Pad 1 slight drift inside deadzone must not override active pad 2
        emit_stick("pad1_lstick", 0.03f, -0.02f, 0.15f);
        CHECK(latest.x.raw_value == 0.9f);
        CHECK(latest.y.raw_value == -0.4f);

        // Pad 2 returns to neutral -> combined stick returns to neutral
        emit_stick("pad2_lstick", 0.0f, 0.0f, 0.15f);
        CHECK(latest.x.raw_value == 0.0f);
        CHECK(latest.y.raw_value == 0.0f);
    }

    SECTION("Hot-plugging replaces controllers cleanly and releases held buttons") {
        auto btn = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
        });
        REQUIRE(btn);

        bool latest = false;
        btn->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                latest = status.button_status.value;
            },
        });

        mock_in->Emit("pad1_a", Common::Input::CallbackStatus{
                                    .type = Common::Input::InputType::Button,
                                    .button_status = {.value = true},
                                });
        CHECK(latest == true);

        // Disconnect pad1/pad2 and connect pad3
        mock_in->ClearLive();
        active_controllers = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad3"}, {"vib", "1"}},
        };
        btn->ForceUpdate();
        CHECK(latest == false);
        CHECK(mock_in->HasLive("pad3_a"));

        mock_in->Emit("pad3_a", Common::Input::CallbackStatus{
                                    .type = Common::Input::InputType::Button,
                                    .button_status = {.value = true},
                                });
        CHECK(latest == true);
    }

    SECTION("Safety guards: recursive fallback, auxiliary probes, and output forwarding") {
        // Recursive fallback referencing engine:any must not infinitely recurse
        const std::string bad_fallback =
            Common::ParamPackage{{"engine", "any"}, {"button", "0"}}.Serialize();
        auto safe_btn = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", "0"},
            {"fallback", bad_fallback},
        });
        REQUIRE(safe_btn);

        // Auxiliary metadata probes return an idle InputDevice
        auto color_probe = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", "0"},
            {"color", "1"},
        });
        REQUIRE(color_probe);
        CHECK_FALSE(color_probe->ReadButton().has_value());

        // Output forwarding reaches connected controllers
        auto out = Common::Input::CreateOutputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
        });
        REQUIRE(out);
        CHECK(out->IsVibrationEnabled());
        CHECK(out->SetVibration({}) == Common::Input::DriverResult::Success);
        CHECK(mock_out->vib_calls == 1); // Only pad1 has vib=1
        CHECK(out->SetLED({}) == Common::Input::DriverResult::Success);
        CHECK(mock_out->led_calls == 2); // Both pad1 and pad2 receive LED updates

        // After provider invalidation, refreshes stay safe no-ops
        provider->Invalidate();
        safe_btn->ForceUpdate();
        CHECK_FALSE(out->IsVibrationEnabled());
    }
}

TEST_CASE("InputSubsystem provides default mappings and button name for engine 'any'",
          "[input_common][any_device]") {
    InputCommon::InputSubsystem subsystem;
    subsystem.Initialize();
    SCOPE_EXIT { subsystem.Shutdown(); };

    const Common::ParamPackage any_device{{"display", "Any"}, {"engine", "any"}};
    const auto buttons = subsystem.GetButtonMappingForDevice(any_device);
    const auto analogs = subsystem.GetAnalogMappingForDevice(any_device);
    const auto motions = subsystem.GetMotionMappingForDevice(any_device);

    CHECK(buttons.size() == Settings::NativeButton::NumButtons);
    CHECK(analogs.size() == Settings::NativeAnalog::NumAnalogs);
    CHECK(motions.size() == Settings::NativeMotion::NumMotions);
    CHECK(buttons.at(Settings::NativeButton::A).Get("engine", "") == "any");
    CHECK(analogs.at(Settings::NativeAnalog::LStick).Get("engine", "") == "any");
    CHECK(motions.at(Settings::NativeMotion::MotionLeft).Get("engine", "") == "any");
    CHECK(subsystem.GetButtonName(buttons.at(Settings::NativeButton::A)) ==
          Common::Input::ButtonNames::Engine);
}
