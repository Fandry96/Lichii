// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/settings_input.h"
#include "hid_core/frontend/input_converter.h"
#include "input_common/drivers/joycon2link.h"
#include "input_common/drivers/mouse.h"
#include "input_common/helpers/any_device.h"
#include "input_common/input_engine.h"
#include "input_common/input_poller.h"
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
        } else if (status.type == Common::Input::InputType::Stick) {
            std::scoped_lock lock{button_mutex};
            last_stick = status.stick_status;
            has_stick = true;
        }
        TriggerOnChange(status);
    }

    void SetInitialStick(const Common::Input::StickStatus& stick) {
        std::scoped_lock lock{button_mutex};
        last_stick = stick;
        has_stick = true;
    }

    void SetInitialButton(const Common::Input::ButtonStatus& button) {
        std::scoped_lock lock{button_mutex};
        last_button = button;
        has_button = true;
        emit_button_on_force_update = true;
    }

    void SetEmitButtonOnForceUpdate(bool enabled) {
        std::scoped_lock lock{button_mutex};
        emit_button_on_force_update = enabled;
    }

    void ForceUpdate() override {
        std::optional<Common::Input::StickStatus> stick_copy;
        std::optional<Common::Input::ButtonStatus> button_copy;
        {
            std::scoped_lock lock{button_mutex};
            if (has_stick) {
                stick_copy = last_stick;
            }
            if (has_button && emit_button_on_force_update) {
                button_copy = last_button;
            }
        }
        if (stick_copy) {
            TriggerOnChange(Common::Input::CallbackStatus{
                .type = Common::Input::InputType::Stick,
                .stick_status = *stick_copy,
            });
        }
        if (button_copy) {
            TriggerOnChange(Common::Input::CallbackStatus{
                .type = Common::Input::InputType::Button,
                .button_status = *button_copy,
            });
        }
    }

    std::string id;
    mutable std::mutex button_mutex;
    Common::Input::ButtonStatus last_button{};
    bool has_button{false};
    bool emit_button_on_force_update{false};
    Common::Input::StickStatus last_stick{};
    bool has_stick{false};
};

class MockInputFactory final : public Common::Input::Factory<Common::Input::InputDevice> {
public:
    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override {
        const std::string id = params.Get("id", "");
        auto dev = std::make_unique<MockInputDevice>(id);
        {
            std::scoped_lock lock{mutex};
            if (const auto it = initial_sticks.find(id); it != initial_sticks.end()) {
                dev->SetInitialStick(it->second);
            }
            if (const auto it = initial_buttons.find(id); it != initial_buttons.end()) {
                dev->SetInitialButton(it->second);
            }
            if (params.Get("emit_btn_force", 0) != 0) {
                dev->SetEmitButtonOnForceUpdate(true);
            }
            ++create_counts[id];
            live[id] = dev.get();
        }
        return dev;
    }

    int CreateCount(const std::string& id) const {
        std::scoped_lock lock{mutex};
        if (const auto it = create_counts.find(id); it != create_counts.end()) {
            return it->second;
        }
        return 0;
    }

    void SetInitialStick(const std::string& id, const Common::Input::StickStatus& stick) {
        std::scoped_lock lock{mutex};
        initial_sticks[id] = stick;
    }

    void SetInitialButton(const std::string& id, const Common::Input::ButtonStatus& button) {
        std::scoped_lock lock{mutex};
        initial_buttons[id] = button;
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
    std::unordered_map<std::string, int> create_counts;
    std::unordered_map<std::string, Common::Input::StickStatus> initial_sticks;
    std::unordered_map<std::string, Common::Input::ButtonStatus> initial_buttons;
};

class MockOutputDevice final : public Common::Input::OutputDevice {
public:
    MockOutputDevice(std::string key_, bool vibration_enabled_, bool vibration_streamed_,
                     bool holds_vibration_, int& led_calls_, int& vib_calls_,
                     std::unordered_map<std::string, int>& vib_by_key_)
        : key{std::move(key_)}, vibration_enabled{vibration_enabled_},
          vibration_streamed{vibration_streamed_}, holds_vibration{holds_vibration_},
          led_calls{led_calls_}, vib_calls{vib_calls_}, vib_by_key{vib_by_key_} {}

    Common::Input::DriverResult SetLED(const Common::Input::LedStatus&) override {
        ++led_calls;
        return Common::Input::DriverResult::Success;
    }

    Common::Input::DriverResult SetVibration(const Common::Input::VibrationStatus&) override {
        ++vib_calls;
        ++vib_by_key[key];
        return Common::Input::DriverResult::Success;
    }

    bool IsVibrationEnabled() override {
        return vibration_enabled;
    }

    bool IsVibrationStreamed() override {
        return vibration_streamed;
    }

    bool HoldsVibration(Common::Input::VibrationSide) override {
        return holds_vibration;
    }

private:
    std::string key;
    bool vibration_enabled;
    bool vibration_streamed;
    bool holds_vibration;
    int& led_calls;
    int& vib_calls;
    std::unordered_map<std::string, int>& vib_by_key;
};

class MockOutputFactory final : public Common::Input::Factory<Common::Input::OutputDevice> {
public:
    std::unique_ptr<Common::Input::OutputDevice> Create(
        const Common::ParamPackage& params) override {
        const bool vib = params.Get("vib", true);
        const bool streamed = params.Get("streamed", false);
        const bool holds = params.Get("holds", true);
        ++create_calls;
        const std::string guid = params.Get("guid", "");
        const std::string key = guid + ":" + std::to_string(params.Get("pad", 0));
        created_guids.push_back(guid);
        created_keys.push_back(key);
        return std::make_unique<MockOutputDevice>(key, vib, streamed, holds, led_calls, vib_calls,
                                                  vib_by_key);
    }

    int led_calls{0};
    int vib_calls{0};
    int create_calls{0};
    std::vector<std::string> created_guids;
    std::vector<std::string> created_keys;
    std::unordered_map<std::string, int> vib_by_key;
};

class TestPollerEngine final : public InputCommon::InputEngine {
public:
    explicit TestPollerEngine(std::string name) : InputCommon::InputEngine(std::move(name)) {}

    void PublishAxis(const PadIdentifier& id, int axis, float value) {
        PreSetController(id);
        PreSetAxis(id, axis);
        SetAxis(id, axis, value);
    }

    void PublishButton(const PadIdentifier& id, int button, bool value) {
        PreSetController(id);
        PreSetButton(id, button);
        SetButton(id, button, value);
    }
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

    int get_devices_calls = 0;
    int analog_mapping_calls = 0;
    int motion_mapping_calls = 0;

    auto provider = std::make_shared<InputCommon::AnyDeviceProvider>();
    provider->get_devices = [&] {
        ++get_devices_calls;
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
        ++analog_mapping_calls;
        InputCommon::AnalogMapping map;
        const std::string guid = dev.Get("guid", "");
        map[Settings::NativeAnalog::LStick] =
            Common::ParamPackage{{"engine", MockEngine}, {"id", guid + "_lstick"}};
        return map;
    };
    provider->get_motion_mapping = [&](const Common::ParamPackage& dev) {
        ++motion_mapping_calls;
        InputCommon::MotionMapping map;
        const std::string guid = dev.Get("guid", "");
        map[Settings::NativeMotion::MotionLeft] =
            Common::ParamPackage{{"engine", MockEngine}, {"id", guid + "_motion"}};
        return map;
    };
    provider->NotifyRefresh(true);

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

        // Pad 2 press while pad 1 held -> still true, no duplicate edge
        press("pad2_a", true);
        CHECK(observed.size() == 1);

        // Pad 1 release while pad 2 still held -> stays true
        press("pad1_a", false);
        CHECK(observed.size() == 1);

        // Pad 2 release -> transitions to false
        press("pad2_a", false);
        REQUIRE(observed.size() == 2);
        CHECK(observed.back() == false);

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

        // Disconnect pad1/pad2 and connect pad3 via main-thread NotifyRefresh
        mock_in->ClearLive();
        active_controllers = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad3"}, {"vib", "1"}},
        };
        provider->NotifyRefresh(true);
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
        int probe_events = 0;
        color_probe->SetCallback({.on_change = [&](const Common::Input::CallbackStatus&) {
            ++probe_events;
        }});
        color_probe->ForceUpdate();
        CHECK(probe_events == 0);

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

    SECTION("Retains held fallback key across hot-plug refresh without spurious release") {
        const std::string fallback =
            Common::ParamPackage{{"engine", MockEngine}, {"id", "kb_hold"}}.Serialize();
        auto btn = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
            {"fallback", fallback},
        });
        REQUIRE(btn);

        std::vector<bool> edges;
        btn->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                edges.push_back(status.button_status.value);
            },
        });

        mock_in->Emit("kb_hold", Common::Input::CallbackStatus{
                                     .type = Common::Input::InputType::Button,
                                     .button_status = {.value = true},
                                 });
        REQUIRE(edges == std::vector<bool>{true});

        // Hot-plug a new controller via NotifyRefresh while kb_hold stays pressed.
        active_controllers.push_back(
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad3"}, {"vib", "1"}});
        provider->NotifyRefresh(true);

        // Must not have emitted a spurious release; pad3 is now attached too.
        CHECK(edges == std::vector<bool>{true});
        btn->ForceUpdate();
        CHECK(edges.back() == true);
        CHECK(mock_in->HasLive("pad3_a"));
    }

    SECTION("Stick scoring matches HID offset scaling and honors outer deadzone/range overrides") {
        auto stick = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"analog", std::to_string(Settings::NativeAnalog::LStick)},
        });
        REQUIRE(stick);

        Common::Input::StickStatus latest{};
        stick->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                latest = status.stick_status;
            },
        });

        // Pad 1: offset=0.4, raw=-0.2 -> (raw+offset)/(1+offset) = 0.2/1.4 = 0.1428 < deadzone 0.15
        Common::Input::CallbackStatus pad1{};
        pad1.type = Common::Input::InputType::Stick;
        pad1.stick_status.x.raw_value = -0.2f;
        pad1.stick_status.x.properties.offset = 0.4f;
        pad1.stick_status.x.properties.deadzone = 0.15f;
        pad1.stick_status.y.properties.deadzone = 0.15f;
        mock_in->Emit("pad1_lstick", pad1);

        // Pad 2: clean deflection 0.18 > deadzone 0.15 must beat HID-neutral pad 1
        Common::Input::CallbackStatus pad2{};
        pad2.type = Common::Input::InputType::Stick;
        pad2.stick_status.x.raw_value = 0.18f;
        pad2.stick_status.x.properties.deadzone = 0.15f;
        pad2.stick_status.y.properties.deadzone = 0.15f;
        mock_in->Emit("pad2_lstick", pad2);
        CHECK(latest.x.raw_value == 0.18f);

        // Outer deadzone=0.5 and range=0.8 override child defaults
        auto strict_stick = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"analog", std::to_string(Settings::NativeAnalog::LStick)},
            {"deadzone", "0.5"},
            {"range", "0.8"},
        });
        REQUIRE(strict_stick);
        Common::Input::StickStatus strict_latest{};
        strict_stick->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                strict_latest = status.stick_status;
            },
        });

        Common::Input::CallbackStatus small_deflect{};
        small_deflect.type = Common::Input::InputType::Stick;
        small_deflect.stick_status.x.raw_value = 0.3f;
        small_deflect.stick_status.x.properties.deadzone = 0.15f;
        mock_in->Emit("pad1_lstick", small_deflect);

        Common::Input::CallbackStatus big_deflect{};
        big_deflect.type = Common::Input::InputType::Stick;
        big_deflect.stick_status.x.raw_value = 0.7f;
        big_deflect.stick_status.x.properties.deadzone = 0.15f;
        mock_in->Emit("pad2_lstick", big_deflect);
        CHECK(strict_latest.x.raw_value == 0.7f);
        CHECK(strict_latest.x.properties.deadzone == 0.5f);
        CHECK(strict_latest.x.properties.range == 0.8f);
    }

    SECTION("Preserves GameCube analog trigger travel, button options, and keyboard motion") {
        // 1. GameCube Trigger callback preserves analog travel alongside digital OR click
        auto zl = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::ZL)},
        });
        REQUIRE(zl);
        Common::Input::CallbackStatus trig_latest{};
        zl->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) { trig_latest = status; },
        });
        Common::Input::CallbackStatus partial_gc{};
        partial_gc.type = Common::Input::InputType::Trigger;
        partial_gc.trigger_status.analog.raw_value = 0.45f;
        partial_gc.trigger_status.analog.properties.range = 1.0f;
        partial_gc.trigger_status.pressed.value = false;
        mock_in->Emit("pad1_zl", partial_gc);
        CHECK(trig_latest.type == Common::Input::InputType::Trigger);
        CHECK(trig_latest.trigger_status.analog.raw_value == 0.45f);
        CHECK_FALSE(trig_latest.trigger_status.pressed.value);

        // 2. Outer button options (toggle/turbo/inverted) propagate into emitted ButtonStatus
        auto opt_btn = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
            {"toggle", "1"},
            {"turbo", "1"},
            {"inverted", "1"},
        });
        REQUIRE(opt_btn);
        Common::Input::ButtonStatus opt_latest{};
        opt_btn->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                opt_latest = status.button_status;
            },
        });
        mock_in->Emit("pad1_a", Common::Input::CallbackStatus{
                                    .type = Common::Input::InputType::Button,
                                    .button_status = {.value = true},
                                });
        CHECK(opt_latest.value == true);
        CHECK(opt_latest.toggle == true);
        CHECK(opt_latest.turbo == true);
        CHECK(opt_latest.inverted == true);

        // 3. Keyboard motion fallback button events forward and refresh via ForceUpdate
        const std::string kb_motion =
            Common::ParamPackage{{"engine", MockEngine}, {"id", "kb_motion"}}.Serialize();
        auto motion = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"motion", std::to_string(Settings::NativeMotion::MotionLeft)},
            {"fallback", kb_motion},
        });
        REQUIRE(motion);
        int motion_btn_events = 0;
        motion->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                if (status.type == Common::Input::InputType::Button && status.button_status.value) {
                    ++motion_btn_events;
                }
            },
        });
        mock_in->Emit("kb_motion", Common::Input::CallbackStatus{
                                       .type = Common::Input::InputType::Button,
                                       .button_status = {.value = true},
                                   });
        CHECK(motion_btn_events == 1);
        motion->ForceUpdate();
        CHECK(motion_btn_events == 2);
    }

    SECTION("Caches controller mappings across refreshes, isolates ForceUpdate, and handles triggers & motion arbitration") {
        // 1. Periodic NotifyRefresh on unchanged controllers does not re-query analog/motion mappings
        const int analog_before = analog_mapping_calls;
        const int motion_before = motion_mapping_calls;
        provider->NotifyRefresh(true);
        CHECK(analog_mapping_calls == analog_before);
        CHECK(motion_mapping_calls == motion_before);

        // 2. ForceUpdate never enumerates provider->get_devices()
        auto btn = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
        });
        const int devices_before = get_devices_calls;
        btn->ForceUpdate();
        CHECK(get_devices_calls == devices_before);

        // 3. Initial stick ForceUpdate samples a stick already held at attach time
        Common::Input::StickStatus held_stick{};
        held_stick.x.raw_value = 0.75f;
        held_stick.y.raw_value = -0.25f;
        mock_in->SetInitialStick("pad1_lstick", held_stick);
        auto stick = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"analog", std::to_string(Settings::NativeAnalog::LStick)},
        });
        Common::Input::StickStatus sampled_stick{};
        stick->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                sampled_stick = status.stick_status;
            },
        });
        stick->ForceUpdate();
        CHECK(sampled_stick.x.raw_value == 0.75f);
        CHECK(sampled_stick.y.raw_value == -0.25f);

        // 4. GameCube Trigger travel preserved with turbo=1, digital fallback produces 1.0 travel,
        //    and unplugging a partially-depressed trigger emits neutral.
        const std::string kb_zl =
            Common::ParamPackage{{"engine", MockEngine}, {"id", "kb_zl"}}.Serialize();
        auto zl = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::ZL)},
            {"fallback", kb_zl},
            {"turbo", "1"},
        });
        Common::Input::CallbackStatus zl_latest{};
        zl->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) { zl_latest = status; },
        });
        Common::Input::CallbackStatus gc_partial{};
        gc_partial.type = Common::Input::InputType::Trigger;
        gc_partial.trigger_status.analog.raw_value = 0.4f;
        gc_partial.trigger_status.analog.properties.range = 1.0f;
        gc_partial.trigger_status.pressed.value = false;
        mock_in->Emit("pad1_zl", gc_partial);
        CHECK(zl_latest.type == Common::Input::InputType::Trigger);
        CHECK(zl_latest.trigger_status.analog.raw_value == 0.4f);
        CHECK(zl_latest.trigger_status.pressed.turbo == true);

        // Release GC trigger to rest (0.0), then press keyboard fallback -> full 1.0 travel
        gc_partial.trigger_status.analog.raw_value = 0.0f;
        mock_in->Emit("pad1_zl", gc_partial);
        mock_in->Emit("kb_zl", Common::Input::CallbackStatus{
                                   .type = Common::Input::InputType::Button,
                                   .button_status = {.value = true},
                               });
        CHECK(zl_latest.type == Common::Input::InputType::Trigger);
        CHECK(zl_latest.trigger_status.analog.raw_value == 1.0f);
        CHECK(zl_latest.trigger_status.pressed.value == true);

        // Release keyboard, re-apply partial GC travel (no click), then unplug pad1 -> neutral emitted
        mock_in->Emit("kb_zl", Common::Input::CallbackStatus{
                                   .type = Common::Input::InputType::Button,
                                   .button_status = {.value = false},
                               });
        gc_partial.trigger_status.analog.raw_value = 0.55f;
        mock_in->Emit("pad1_zl", gc_partial);
        CHECK(zl_latest.trigger_status.analog.raw_value == 0.55f);
        active_controllers = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad2"}, {"vib", "0"}},
        };
        provider->NotifyRefresh(true);
        CHECK(zl_latest.type == Common::Input::InputType::Button);
        CHECK(zl_latest.button_status.value == false);

        // 5. Held keyboard motion suppresses idle physical motion until released
        const std::string kb_mot =
            Common::ParamPackage{{"engine", MockEngine}, {"id", "kb_mot2"}}.Serialize();
        auto mot = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"motion", std::to_string(Settings::NativeMotion::MotionLeft)},
            {"fallback", kb_mot},
        });
        int physical_motion_count = 0;
        mot->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                if (status.type == Common::Input::InputType::Motion) {
                    ++physical_motion_count;
                }
            },
        });
        mock_in->Emit("kb_mot2", Common::Input::CallbackStatus{
                                     .type = Common::Input::InputType::Button,
                                     .button_status = {.value = true},
                                 });
        mock_in->Emit("pad2_motion", Common::Input::CallbackStatus{
                                         .type = Common::Input::InputType::Motion,
                                     });
        CHECK(physical_motion_count == 0);
        mock_in->Emit("kb_mot2", Common::Input::CallbackStatus{
                                     .type = Common::Input::InputType::Button,
                                     .button_status = {.value = false},
                                 });
        mock_in->Emit("pad2_motion", Common::Input::CallbackStatus{
                                         .type = Common::Input::InputType::Motion,
                                     });
        CHECK(physical_motion_count == 1);

        // 6. Disconnecting the last active physical gyro emits a neutral motion sample
        Common::Input::CallbackStatus last_motion{};
        mot->SetCallback({
            .on_change = [&](const Common::Input::CallbackStatus& status) {
                if (status.type == Common::Input::InputType::Motion) {
                    ++physical_motion_count;
                    last_motion = status;
                }
            },
        });
        Common::Input::CallbackStatus moving_gyro{.type = Common::Input::InputType::Motion};
        moving_gyro.motion_status.gyro.x.raw_value = 0.75f;
        mock_in->Emit("pad2_motion", moving_gyro);
        CHECK(last_motion.motion_status.gyro.x.raw_value == 0.75f);

        active_controllers.clear();
        provider->NotifyRefresh(true);
        CHECK(physical_motion_count == 3);
        CHECK(last_motion.motion_status.gyro.x.raw_value == 0.0f);

        // 7. Inverted digital fallback preserves analog inversion when GameCube trigger is idle
        zl.reset();
        active_controllers = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad1"}, {"vib", "0"}},
        };
        provider->NotifyRefresh(true);
        auto inv_zl = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::ZL)},
            {"fallback", kb_zl},
            {"inverted", "1"},
        });
        Common::Input::CallbackStatus inv_latest{};
        inv_zl->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& s) {
            inv_latest = s;
        }});
        Common::Input::CallbackStatus idle_gc{.type = Common::Input::InputType::Trigger};
        idle_gc.trigger_status.analog.raw_value = 0.0f;
        idle_gc.trigger_status.analog.value = 0.0f;
        mock_in->Emit("pad1_zl", idle_gc);
        mock_in->Emit("kb_zl", Common::Input::CallbackStatus{
                                   .type = Common::Input::InputType::Button,
                                   .button_status = {.value = true},
                               });
        CHECK(inv_latest.type == Common::Input::InputType::Trigger);
        CHECK(inv_latest.trigger_status.pressed.inverted == true);
        CHECK(inv_latest.trigger_status.analog.properties.inverted == true);
        CHECK(inv_latest.trigger_status.analog.raw_value == 1.0f);

        // 8. RefreshSubscription Cancel blocks further deliveries safely
        int calls = 0;
        auto sub = provider->RegisterRefreshHook([&] { ++calls; });
        sub->Invoke();
        CHECK(calls == 1);
        sub->Cancel();
        sub->Invoke();
        CHECK(calls == 1);
    }

    SECTION("Samples held buttons on hot-plug, deduplicates ForceUpdate motion, arbitrates dual gyros, converts trigger flags, and reports streamed vibration") {
        // 1. Newly hot-plugged controller with an already-held button is sampled immediately
        auto btn = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
        });
        REQUIRE(btn);
        std::vector<bool> btn_edges;
        btn->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
            btn_edges.push_back(status.button_status.value);
        }});
        mock_in->SetInitialButton("pad3_a", Common::Input::ButtonStatus{.value = true});
        active_controllers.push_back(
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad3"}, {"vib", "1"}});
        provider->NotifyRefresh(true);
        REQUIRE(btn_edges == std::vector<bool>{true});

        // Releasing pad3 after removing pad1 (index shift) still delivers via stable source_id
        active_controllers = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad2"}, {"vib", "0"}},
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad3"}, {"vib", "1"}},
        };
        provider->NotifyRefresh(true);
        CHECK(btn_edges == std::vector<bool>{true});
        mock_in->Emit("pad3_a", Common::Input::CallbackStatus{
                                    .type = Common::Input::InputType::Button,
                                    .button_status = {.value = false},
                                });
        REQUIRE(btn_edges == std::vector<bool>{true, false});

        // 2. Keyboard motion ForceUpdate does not double-emit when child emits its own callback
        const std::string live_kb_motion =
            Common::ParamPackage{{"engine", MockEngine},
                                 {"id", "kb_motion_live"},
                                 {"emit_btn_force", "1"}}
                .Serialize();
        auto motion = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"motion", std::to_string(Settings::NativeMotion::MotionLeft)},
            {"fallback", live_kb_motion},
        });
        REQUIRE(motion);
        int kb_motion_events = 0;
        motion->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
            if (status.type == Common::Input::InputType::Button && status.button_status.value) {
                ++kb_motion_events;
            }
        }});
        mock_in->Emit("kb_motion_live", Common::Input::CallbackStatus{
                                            .type = Common::Input::InputType::Button,
                                            .button_status = {.value = true},
                                        });
        CHECK(kb_motion_events == 1);
        motion->ForceUpdate();
        CHECK(kb_motion_events == 2);
        mock_in->Emit("kb_motion_live", Common::Input::CallbackStatus{
                                            .type = Common::Input::InputType::Button,
                                            .button_status = {.value = false},
                                        });

        // 3. Dual physical gyro streams arbitrate to a single active source
        std::vector<float> forwarded_gyro_x;
        motion->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
            if (status.type == Common::Input::InputType::Motion) {
                forwarded_gyro_x.push_back(status.motion_status.gyro.x.raw_value);
            }
        }});
        Common::Input::CallbackStatus pad2_moving{.type = Common::Input::InputType::Motion};
        pad2_moving.motion_status.gyro.x.raw_value = 0.6f;
        mock_in->Emit("pad2_motion", pad2_moving);

        Common::Input::CallbackStatus pad3_idle{.type = Common::Input::InputType::Motion};
        pad3_idle.motion_status.gyro.x.raw_value = 0.0f;
        mock_in->Emit("pad3_motion", pad3_idle);
        REQUIRE(forwarded_gyro_x == std::vector<float>{0.6f});

        // Once pad2 settles to idle, active movement on pad3 takes over cleanly
        Common::Input::CallbackStatus pad2_idle{.type = Common::Input::InputType::Motion};
        pad2_idle.motion_status.gyro.x.raw_value = 0.0f;
        mock_in->Emit("pad2_motion", pad2_idle);
        Common::Input::CallbackStatus pad3_moving{.type = Common::Input::InputType::Motion};
        pad3_moving.motion_status.gyro.x.raw_value = 0.8f;
        mock_in->Emit("pad3_motion", pad3_moving);
        REQUIRE(forwarded_gyro_x == std::vector<float>{0.6f, 0.0f, 0.8f});

        // Disconnecting the active physical gyro (pad3) resets neutral even with pad2 attached
        active_controllers = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad2"}, {"vib", "0"}},
        };
        provider->NotifyRefresh(true);
        REQUIRE(forwarded_gyro_x == std::vector<float>{0.6f, 0.0f, 0.8f, 0.0f});

        // 4. Core::HID::TransformToButton preserves toggle/turbo/inverted on Trigger status
        auto zl_flags = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::ZL)},
            {"toggle", "1"},
            {"turbo", "1"},
            {"inverted", "1"},
        });
        REQUIRE(zl_flags);
        Common::Input::CallbackStatus trig_cb{};
        zl_flags->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
            trig_cb = status;
        }});
        Common::Input::CallbackStatus raw_trig{.type = Common::Input::InputType::Trigger};
        raw_trig.trigger_status.analog.raw_value = 0.4f;
        raw_trig.trigger_status.analog.properties.range = 1.0f;
        raw_trig.trigger_status.pressed.value = false;
        mock_in->Emit("pad2_zl", raw_trig);
        REQUIRE(trig_cb.type == Common::Input::InputType::Trigger);
        const auto converted = Core::HID::TransformToButton(trig_cb);
        CHECK(converted.toggle == true);
        CHECK(converted.turbo == true);
        CHECK(converted.inverted == true);
        CHECK(converted.value == true); // inverted from false once

        // 5. AnyOutputDevice::IsVibrationStreamed requires all enabled targets to be streamed
        auto out = Common::Input::CreateOutputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
        });
        REQUIRE(out);
        CHECK_FALSE(out->IsVibrationStreamed()); // pad2 has vib=0

        active_controllers = {
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "pad_s1"}, {"vib", "1"}, {"streamed", "1"}},
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "pad_novib"}, {"vib", "0"}, {"streamed", "0"}},
        };
        provider->NotifyRefresh(true);
        CHECK(out->IsVibrationStreamed());

        active_controllers.push_back(Common::ParamPackage{
            {"engine", MockEngine}, {"guid", "pad_ns"}, {"vib", "1"}, {"streamed", "0"}});
        provider->NotifyRefresh(true);
        CHECK_FALSE(out->IsVibrationStreamed());

        // 6. AnyOutputDevice::HoldsVibration requires all enabled targets to hold the value
        active_controllers = {
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "pad_novib"}, {"vib", "0"}, {"holds", "0"}},
        };
        provider->NotifyRefresh(true);
        CHECK_FALSE(out->HoldsVibration(Common::Input::VibrationSide::Both));

        active_controllers.push_back(Common::ParamPackage{
            {"engine", MockEngine}, {"guid", "pad_h1"}, {"vib", "1"}, {"holds", "1"}});
        provider->NotifyRefresh(true);
        CHECK(out->HoldsVibration(Common::Input::VibrationSide::Both));

        active_controllers.push_back(Common::ParamPackage{
            {"engine", MockEngine}, {"guid", "pad_h0"}, {"vib", "1"}, {"holds", "0"}});
        provider->NotifyRefresh(true);
        CHECK_FALSE(out->HoldsVibration(Common::Input::VibrationSide::Both));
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
    CHECK(subsystem.IsController(any_device));
    CHECK(subsystem.IsController(analogs.at(Settings::NativeAnalog::LStick)));

    // Desktop "mouse" must never be attached as an "Any" physical controller (nor opened as output)
    const auto devices = subsystem.GetInputDevices();
    bool saw_mouse = false;
    for (const auto& d : devices) {
        if (d.Get("engine", "") == "mouse") {
            saw_mouse = true;
        }
    }
    CHECK(saw_mouse);

    auto any_rstick = Common::Input::CreateInputDevice(analogs.at(Settings::NativeAnalog::RStick));
    REQUIRE(any_rstick);
    int rstick_non_zero = 0;
    any_rstick->SetCallback({
        .on_change = [&](const Common::Input::CallbackStatus& status) {
            if (status.type == Common::Input::InputType::Stick &&
                (status.stick_status.x.raw_value != 0.0f ||
                 status.stick_status.y.raw_value != 0.0f)) {
                ++rstick_non_zero;
            }
        },
    });
    subsystem.GetMouse()->PressButton(0, 0, InputCommon::MouseButton::Left);
    subsystem.GetMouse()->Move(50, 50, 0, 0);
    subsystem.GetMouse()->NotifyChanged();
    subsystem.GetMouse()->ReleaseButton(InputCommon::MouseButton::Left);
    any_rstick->ForceUpdate();
    CHECK(rstick_non_zero == 0);
}

TEST_CASE("AnyDeviceProvider filters non-controller engines, deduplicates Dual Joy-Con outputs, "
          "fixes analog offset/inverted trigger fallback, and suppresses released motion ForceUpdate",
          "[input_common][any_device]") {
    constexpr const char* MockEngine = "mock_any_fixes_test";
    constexpr const char* TestAnyEngine = "any_test_fixes_factory";

    auto mock_in = std::make_shared<MockInputFactory>();
    auto mock_out = std::make_shared<MockOutputFactory>();
    Common::Input::RegisterInputFactory(MockEngine, mock_in);
    Common::Input::RegisterOutputFactory(MockEngine, mock_out);

    std::vector<Common::ParamPackage> active_devices = {
        Common::ParamPackage{{"engine", "mouse"}, {"display", "Keyboard/Mouse"}},
        Common::ParamPackage{{"engine", "keyboard"}, {"display", "Keyboard"}},
        Common::ParamPackage{{"engine", "tas"}, {"display", "TAS"}},
        Common::ParamPackage{{"engine", "virtual_gamepad"}, {"display", "Virtual"}},
        Common::ParamPackage{{"engine", MockEngine}, {"guid", "joycon_l"}, {"port", "0"}, {"vib", "1"}},
        Common::ParamPackage{{"engine", MockEngine}, {"guid", "joycon_r"}, {"port", "0"}, {"vib", "1"}},
        Common::ParamPackage{{"engine", MockEngine},
                             {"guid", "joycon_r"},
                             {"guid2", "joycon_l"},
                             {"port", "0"},
                             {"vib", "1"}},
    };

    auto provider = std::make_shared<InputCommon::AnyDeviceProvider>();
    provider->get_devices = [&] { return active_devices; };
    provider->is_controller = [](const Common::ParamPackage&) {
        // Deliberately permissive to verify NotifyRefresh itself rejects mouse/keyboard/tas/virtual
        return true;
    };
    provider->get_button_mapping = [&](const Common::ParamPackage& dev) {
        InputCommon::ButtonMapping map;
        const std::string guid = dev.Get("guid", "");
        const std::string suffix = dev.Has("guid2") ? "_dual" : "";
        map[Settings::NativeButton::ZL] =
            Common::ParamPackage{{"engine", MockEngine}, {"id", guid + suffix + "_zl"}};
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
    provider->NotifyRefresh(true);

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

    SECTION("Excludes mouse/keyboard/tas/virtual_gamepad and deduplicates Dual Joy-Con outputs") {
        const auto snap = provider->GetSnapshot();
        REQUIRE(snap);
        for (const auto& entry : *snap) {
            CHECK(entry.device_param.Get("engine", "") == MockEngine);
        }

        auto out = Common::Input::CreateOutputDevice(Common::ParamPackage{{"engine", TestAnyEngine}});
        REQUIRE(out);
        CHECK(out->SetVibration({}) == Common::Input::DriverResult::Success);
        // joycon_r appears both standalone and as primary guid in Dual Joy-Con: must open only once
        CHECK(mock_out->create_calls == 2);
        CHECK(mock_out->created_guids == std::vector<std::string>{"joycon_l", "joycon_r"});
        CHECK(mock_out->vib_calls == 2);
    }

    SECTION("SanitizeAnalogValue subtracts offset matching Core::HID::SanitizeAnalog") {
        active_devices = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad1"}, {"port", "0"}},
        };
        provider->NotifyRefresh(true);

        auto zl = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::ZL)},
        });
        REQUIRE(zl);

        bool pressed = false;
        zl->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
            pressed = status.button_status.value;
        }});

        const auto emit_analog = [&](float raw, float offset) {
            Common::Input::CallbackStatus cb{};
            cb.type = Common::Input::InputType::Analog;
            cb.analog_status.raw_value = raw;
            cb.analog_status.properties.offset = offset;
            cb.analog_status.properties.deadzone = 0.1f;
            cb.analog_status.properties.range = 1.0f;
            cb.analog_status.properties.threshold = 0.5f;
            mock_in->Emit("pad1_zl", cb);
        };

        // With offset=0.25: 0.35 - 0.25 = 0.10 <= deadzone (0.10) -> must stay released
        emit_analog(0.35f, 0.25f);
        CHECK_FALSE(pressed);

        // 0.90 - 0.25 = 0.65 -> (0.65 - 0.10) / 0.90 = 0.611 > 0.5 -> pressed
        emit_analog(0.90f, 0.25f);
        CHECK(pressed);

        // Negative offset: -0.25 - (-0.25) = 0.0 -> released
        emit_analog(-0.25f, -0.25f);
        CHECK_FALSE(pressed);
    }

    SECTION("Inverted=1 trigger + digital fallback converts consistently via TransformToTrigger") {
        active_devices = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad1"}, {"port", "0"}},
        };
        provider->NotifyRefresh(true);

        const std::string kb_zl =
            Common::ParamPackage{{"engine", MockEngine}, {"id", "kb_inv_zl"}}.Serialize();
        auto inv_zl = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::ZL)},
            {"fallback", kb_zl},
            {"inverted", "1"},
        });
        REQUIRE(inv_zl);

        Common::Input::CallbackStatus latest{};
        inv_zl->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
            latest = status;
        }});

        Common::Input::CallbackStatus idle_gc{.type = Common::Input::InputType::Trigger};
        idle_gc.trigger_status.analog.raw_value = 0.0f;
        idle_gc.trigger_status.analog.properties.range = 1.0f;
        idle_gc.trigger_status.pressed.value = false;
        mock_in->Emit("pad1_zl", idle_gc);

        // Released physical fallback with inverted=1 -> logically pressed (full 1.0 travel)
        auto transformed_released = Core::HID::TransformToTrigger(latest);
        CHECK_THAT(transformed_released.analog.value, Catch::Matchers::WithinAbs(1.0f, 1e-4f));
        CHECK(transformed_released.pressed.value == true);
        CHECK(Core::HID::TransformToButton(latest).value == true);

        // Pressed physical fallback with inverted=1 -> logically released (0.0 travel)
        mock_in->Emit("kb_inv_zl", Common::Input::CallbackStatus{
                                       .type = Common::Input::InputType::Button,
                                       .button_status = {.value = true},
                                   });
        auto transformed_pressed = Core::HID::TransformToTrigger(latest);
        CHECK_THAT(transformed_pressed.analog.value, Catch::Matchers::WithinAbs(0.0f, 1e-4f));
        CHECK(transformed_pressed.pressed.value == false);
        CHECK(Core::HID::TransformToButton(latest).value == false);

        // Release physical fallback -> logically pressed again (full 1.0 travel)
        mock_in->Emit("kb_inv_zl", Common::Input::CallbackStatus{
                                       .type = Common::Input::InputType::Button,
                                       .button_status = {.value = false},
                                   });
        transformed_released = Core::HID::TransformToTrigger(latest);
        CHECK_THAT(transformed_released.analog.value, Catch::Matchers::WithinAbs(1.0f, 1e-4f));
        CHECK(transformed_released.pressed.value == true);
        CHECK(Core::HID::TransformToButton(latest).value == true);
    }

    SECTION("Released keyboard motion ForceUpdate does not interfere with physical gyro") {
        active_devices = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad1"}, {"port", "0"}},
        };
        provider->NotifyRefresh(true);

        mock_in->SetInitialButton("kb_mot_rel", Common::Input::ButtonStatus{.value = false});
        const std::string kb_mot =
            Common::ParamPackage{{"engine", MockEngine},
                                 {"id", "kb_mot_rel"},
                                 {"emit_btn_force", "1"}}
                .Serialize();
        auto motion = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"motion", std::to_string(Settings::NativeMotion::MotionLeft)},
            {"fallback", kb_mot},
            {"threshold", "0.025"},
        });
        REQUIRE(motion);

        std::vector<bool> button_events;
        std::vector<float> gyro_x_events;
        float last_threshold = 0.0f;
        motion->SetCallback({
            .on_change =
                [&](const Common::Input::CallbackStatus& status) {
                    if (status.type == Common::Input::InputType::Button) {
                        button_events.push_back(status.button_status.value);
                    } else if (status.type == Common::Input::InputType::Motion) {
                        gyro_x_events.push_back(status.motion_status.gyro.x.raw_value);
                        last_threshold = status.motion_status.gyro.x.properties.threshold;
                    }
                },
        });

        Common::Input::CallbackStatus gyro_sample{.type = Common::Input::InputType::Motion};
        gyro_sample.motion_status.gyro.x.raw_value = 0.75f;
        mock_in->Emit("pad1_motion", gyro_sample);
        CHECK(gyro_x_events == std::vector<float>{0.75f});
        CHECK_THAT(last_threshold, Catch::Matchers::WithinAbs(0.025f, 1e-5f));

        // 60 Hz ForceUpdate while keyboard motion is released must NOT emit Button{false}
        motion->ForceUpdate();
        motion->ForceUpdate();
        CHECK(button_events.empty());

        // Press and release keyboard motion -> emits true then false once, then stays silent
        mock_in->Emit("kb_mot_rel", Common::Input::CallbackStatus{
                                         .type = Common::Input::InputType::Button,
                                         .button_status = {.value = true},
                                     });
        mock_in->Emit("kb_mot_rel", Common::Input::CallbackStatus{
                                         .type = Common::Input::InputType::Button,
                                         .button_status = {.value = false},
                                     });
        CHECK(button_events == std::vector<bool>{true, false});

        motion->ForceUpdate();
        CHECK(button_events == std::vector<bool>{true, false});
    }

    SECTION("AnyInputFactory forwards outer stick offset_x/offset_y and invert_x/invert_y") {
        active_devices = {
            Common::ParamPackage{{"engine", MockEngine}, {"guid", "pad1"}, {"port", "0"}},
        };
        provider->NotifyRefresh(true);

        auto stick = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"analog", std::to_string(Settings::NativeAnalog::LStick)},
            {"offset_x", "0.12"},
            {"offset_y", "-0.08"},
            {"invert_x", "-"},
            {"invert_y", "-"},
        });
        REQUIRE(stick);

        Common::Input::StickStatus latest{};
        stick->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
            latest = status.stick_status;
        }});

        Common::Input::CallbackStatus sample{.type = Common::Input::InputType::Stick};
        sample.stick_status.x.raw_value = 0.5f;
        sample.stick_status.y.raw_value = 0.3f;
        sample.stick_status.y.properties.inverted = true;
        mock_in->Emit("pad1_lstick", sample);

        CHECK_THAT(latest.x.properties.offset, Catch::Matchers::WithinAbs(0.12f, 1e-5f));
        CHECK_THAT(latest.y.properties.offset, Catch::Matchers::WithinAbs(-0.08f, 1e-5f));
        CHECK(latest.x.properties.inverted == true);
        CHECK(latest.y.properties.inverted == false); // toggled from true
    }
}

TEST_CASE("AnyDeviceProvider excludes Android overlay port=100, suppresses split Joy-Con "
          "constituents, routes Left/Right rumble, and ignores idle JoyCon2Link hands",
          "[input_common][any_device]") {
    constexpr const char* MockEngine = "mock_any_wave_audit";
    constexpr const char* TestAnyEngine = "any_test_wave_audit";

    auto mock_in = std::make_shared<MockInputFactory>();
    auto mock_out = std::make_shared<MockOutputFactory>();
    Common::Input::RegisterInputFactory(MockEngine, mock_in);
    Common::Input::RegisterOutputFactory(MockEngine, mock_out);

    std::vector<Common::ParamPackage> active_devices;
    int button_mapping_queries = 0;

    auto provider = std::make_shared<InputCommon::AnyDeviceProvider>();
    provider->get_devices = [&] { return active_devices; };
    provider->is_controller = [](const Common::ParamPackage&) { return true; };
    provider->get_button_mapping = [&](const Common::ParamPackage& dev) {
        ++button_mapping_queries;
        InputCommon::ButtonMapping map;
        const std::string engine = dev.Get("engine", "");
        const std::string guid1 = dev.Get("guid", "");
        const int port = dev.Get("port", 0);
        const int pad = dev.Get("pad", 0);
        if (dev.Has("guid2")) {
            const std::string guid2 = dev.Get("guid2", "");
            const bool sdl_order = (pad == 0 && engine == MockEngine);
            const std::string left_guid = sdl_order ? guid2 : guid1;
            const std::string right_guid = sdl_order ? guid1 : guid2;
            const int left_pad = (pad == 5) ? 1 : 0;
            const int right_pad = (pad == 5) ? 2 : (pad == 0 ? 0 : 1);
            map[Settings::NativeButton::DRight] =
                Common::ParamPackage{{"engine", engine},
                                     {"guid", left_guid},
                                     {"port", std::to_string(port)},
                                     {"pad", std::to_string(left_pad)},
                                     {"id", left_guid + "_dright"}};
            map[Settings::NativeButton::A] =
                Common::ParamPackage{{"engine", engine},
                                     {"guid", right_guid},
                                     {"port", std::to_string(port)},
                                     {"pad", std::to_string(right_pad)},
                                     {"id", right_guid + "_a"}};
        } else {
            map[Settings::NativeButton::DRight] =
                Common::ParamPackage{{"engine", engine},
                                     {"guid", guid1},
                                     {"port", std::to_string(port)},
                                     {"pad", std::to_string(pad)},
                                     {"id", guid1 + "_single_dright"}};
            map[Settings::NativeButton::A] =
                Common::ParamPackage{{"engine", engine},
                                     {"guid", guid1},
                                     {"port", std::to_string(port)},
                                     {"pad", std::to_string(pad)},
                                     {"id", guid1 + "_single_a"}};
        }
        return map;
    };
    provider->get_analog_mapping = [](const Common::ParamPackage&) {
        return InputCommon::AnalogMapping{};
    };
    provider->get_motion_mapping = [](const Common::ParamPackage&) {
        return InputCommon::MotionMapping{};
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

    SECTION("Android touch overlay device (port=100) is excluded from input and rumble outputs") {
        auto android_out = std::make_shared<MockOutputFactory>();
        Common::Input::RegisterOutputFactory("android", android_out);
        SCOPE_EXIT { Common::Input::UnregisterOutputFactory("android"); };

        active_devices = {
            Common::ParamPackage{
                {"engine", "android"}, {"guid", "00000000000000000000000000000000"}, {"port", "100"}},
            Common::ParamPackage{
                {"engine", "android"}, {"guid", "054c0ce6000000000000000000000000"}, {"port", "0"}},
        };
        provider->NotifyRefresh(true);

        const auto snap = provider->GetSnapshot();
        REQUIRE(snap);
        REQUIRE(snap->size() == 1);
        CHECK((*snap)[0].device_param.Get("port", -1) == 0);
        CHECK(button_mapping_queries == 1);

        auto out = Common::Input::CreateOutputDevice(Common::ParamPackage{{"engine", TestAnyEngine}});
        REQUIRE(out);
        CHECK(out->SetVibration({}) == Common::Input::DriverResult::Success);
        CHECK(android_out->created_guids ==
              std::vector<std::string>{"054c0ce6000000000000000000000000"});
        CHECK(android_out->vib_calls == 1);
    }

    SECTION("Composite guid2 suppresses standalone pad=0/1/2/4/5 single-hand inputs, deduplicates "
            "identical child ParamPackages, and routes Left vs Right rumble outputs") {
        // JoyCon2Link-style (pad=0 Left, pad=1 Right, pad=2 Dual) + Joycons-style (pad=4 & pad=5
        // Dual, plus standalone pad=3 Pro on same port) + full-pad controller
        active_devices = {
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "j2l_l"}, {"port", "0"}, {"pad", "0"}, {"vib", "1"}},
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "j2l_r"}, {"port", "0"}, {"pad", "1"}, {"vib", "1"}},
            Common::ParamPackage{{"engine", MockEngine},
                                 {"guid", "j2l_l"},
                                 {"guid2", "j2l_r"},
                                 {"port", "0"},
                                 {"pad", "2"},
                                 {"vib", "1"}},
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "jc4_l"}, {"port", "1"}, {"pad", "0"}, {"vib", "1"}},
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "jc4_r"}, {"port", "1"}, {"pad", "1"}, {"vib", "1"}},
            Common::ParamPackage{{"engine", MockEngine},
                                 {"guid", "jc4_l"},
                                 {"guid2", "jc4_r"},
                                 {"port", "1"},
                                 {"pad", "4"},
                                 {"vib", "1"}},
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "jc5_l"}, {"port", "2"}, {"pad", "1"}, {"vib", "1"}},
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "jc5_r"}, {"port", "2"}, {"pad", "2"}, {"vib", "1"}},
            Common::ParamPackage{
                {"engine", MockEngine}, {"guid", "jc_pro"}, {"port", "2"}, {"pad", "3"}, {"vib", "1"}},
            Common::ParamPackage{{"engine", MockEngine},
                                 {"guid", "jc5_l"},
                                 {"guid2", "jc5_r"},
                                 {"port", "2"},
                                 {"pad", "5"},
                                 {"vib", "1"}},
        };
        provider->NotifyRefresh(true);

        const auto snap = provider->GetSnapshot();
        REQUIRE(snap);
        // Only the 3 Dual composites + the standalone Pro Controller remain (all 6 single hands suppressed)
        REQUIRE(snap->size() == 4);
        CHECK(button_mapping_queries == 4);

        // If fallback and a controller produce identical serialized ParamPackage, RebuildFromSnapshot
        // deduplicates so the child InputDevice is created only once.
        const std::string dup_fallback =
            Common::ParamPackage{{"engine", MockEngine},
                                 {"guid", "jc_pro"},
                                 {"port", "2"},
                                 {"pad", "3"},
                                 {"id", "jc_pro_single_a"}}
                .Serialize();
        auto btn_a = Common::Input::CreateInputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
            {"fallback", dup_fallback},
        });
        REQUIRE(btn_a);
        CHECK(mock_in->CreateCount("jc_pro_single_a") == 1);
        CHECK_FALSE(mock_in->HasLive("j2l_l_single_a"));
        CHECK_FALSE(mock_in->HasLive("j2l_r_single_a"));
        CHECK(mock_in->HasLive("j2l_r_a"));

        // EmulatedController constructs outputs[LeftIndex] from DRight and outputs[RightIndex] from A
        auto left_out = Common::Input::CreateOutputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::DRight)},
            {"output", "1"},
        });
        auto right_out = Common::Input::CreateOutputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
            {"output", "1"},
        });
        REQUIRE(left_out);
        REQUIRE(right_out);

        Common::Input::VibrationStatus left_vib{
            .low_amplitude = 0.6f,
            .high_amplitude = 0.6f,
            .type = Common::Input::VibrationAmplificationType::Linear,
            .side = Common::Input::VibrationSide::Left,
        };
        CHECK(left_out->SetVibration(left_vib) == Common::Input::DriverResult::Success);
        // Left output vibrates the 3 Left hands + the full-pad Pro Controller, NEVER the 3 Right hands
        CHECK(mock_out->vib_by_key["j2l_l:0"] == 1);
        CHECK(mock_out->vib_by_key["jc4_l:0"] == 1);
        CHECK(mock_out->vib_by_key["jc5_l:1"] == 1);
        CHECK(mock_out->vib_by_key["jc_pro:3"] == 1);
        CHECK(mock_out->vib_by_key["j2l_r:1"] == 0);
        CHECK(mock_out->vib_by_key["jc4_r:1"] == 0);
        CHECK(mock_out->vib_by_key["jc5_r:2"] == 0);

        Common::Input::VibrationStatus right_vib{
            .low_amplitude = 0.6f,
            .high_amplitude = 0.6f,
            .type = Common::Input::VibrationAmplificationType::Linear,
            .side = Common::Input::VibrationSide::Right,
        };
        CHECK(right_out->SetVibration(right_vib) == Common::Input::DriverResult::Success);
        // Right output vibrates the 3 Right hands + the full-pad Pro Controller, NEVER the 3 Left hands
        CHECK(mock_out->vib_by_key["j2l_r:1"] == 1);
        CHECK(mock_out->vib_by_key["jc4_r:1"] == 1);
        CHECK(mock_out->vib_by_key["jc5_r:2"] == 1);
        CHECK(mock_out->vib_by_key["jc_pro:3"] == 2);
        CHECK(mock_out->vib_by_key["j2l_l:0"] == 1);
        CHECK(mock_out->vib_by_key["jc4_l:0"] == 1);
        CHECK(mock_out->vib_by_key["jc5_l:1"] == 1);
    }

    SECTION("Idle JoyCon2Link Direct with 0 live hands does not poison IsVibrationStreamed or "
            "HoldsVibration, and activates once a hand connects") {
        const bool saved_direct = Settings::values.enable_joycon2link_direct.GetValue();
        const bool saved_vib = Settings::values.vibration_enabled.GetValue();
        Settings::values.enable_joycon2link_direct.SetValue(true);
        Settings::values.vibration_enabled.SetValue(true);

        constexpr const char* TestJ2LEngine = "joycon2link_any_test";
        auto j2l = std::make_shared<InputCommon::JoyCon2Link>(TestJ2LEngine, 0);
        Common::Input::RegisterInputFactory(TestJ2LEngine,
                                            std::make_shared<InputCommon::InputFactory>(j2l));
        Common::Input::RegisterOutputFactory(TestJ2LEngine,
                                             std::make_shared<InputCommon::OutputFactory>(j2l));
        SCOPE_EXIT {
            Common::Input::UnregisterInputFactory(TestJ2LEngine);
            Common::Input::UnregisterOutputFactory(TestJ2LEngine);
            j2l.reset();
            Settings::values.enable_joycon2link_direct.SetValue(saved_direct);
            Settings::values.vibration_enabled.SetValue(saved_vib);
        };
        REQUIRE(j2l->GetListenPort() != 0);

        provider->get_devices = [&] {
            auto list = j2l->GetInputDevices();
            for (const auto& d : active_devices) {
                list.push_back(d);
            }
            return list;
        };
        provider->get_button_mapping = [&](const Common::ParamPackage& dev) {
            if (dev.Get("engine", "") == TestJ2LEngine) {
                return j2l->GetButtonMappingForDevice(dev);
            }
            return InputCommon::ButtonMapping{};
        };

        // 1. Only idle JoyCon2Link listening (0 live hands): vibration is not enabled
        active_devices.clear();
        provider->NotifyRefresh(true);
        auto left_out = Common::Input::CreateOutputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::DRight)},
        });
        auto right_out = Common::Input::CreateOutputDevice(Common::ParamPackage{
            {"engine", TestAnyEngine},
            {"button", std::to_string(Settings::NativeButton::A)},
        });
        REQUIRE(left_out);
        REQUIRE(right_out);
        CHECK_FALSE(left_out->IsVibrationEnabled());
        CHECK_FALSE(right_out->IsVibrationEnabled());

        // 2. Connect a streamed DualSense-like controller alongside idle JoyCon2Link:
        //    IsVibrationStreamed and HoldsVibration must stay true!
        active_devices = {
            Common::ParamPackage{{"engine", MockEngine},
                                 {"guid", "dualsense"},
                                 {"vib", "1"},
                                 {"streamed", "1"},
                                 {"holds", "1"}},
        };
        provider->NotifyRefresh(true);
        CHECK(left_out->IsVibrationEnabled());
        CHECK(left_out->IsVibrationStreamed());
        CHECK(left_out->HoldsVibration(Common::Input::VibrationSide::Left));
        CHECK(right_out->IsVibrationStreamed());
        CHECK(right_out->HoldsVibration(Common::Input::VibrationSide::Right));

        // 3. Connect ONLY the Left JoyCon2Link hand over loopback UDP:
        //    Left output becomes live on JoyCon2Link; Right output remains unaffected by idle right hand!
        boost::asio::io_context io;
        boost::asio::ip::udp::socket sender{
            io, boost::asio::ip::udp::endpoint{boost::asio::ip::address_v4::loopback(), 0}};
        std::array<std::uint8_t, 52> packet{'J', '2', 'L', 'K', 1, 0, 1, 0};
        const std::uint64_t ts = 10000;
        for (std::size_t i = 0; i < 8; ++i) {
            packet[8 + i] = static_cast<std::uint8_t>(ts >> (8 * i));
        }
        sender.send_to(
            boost::asio::buffer(packet),
            {boost::asio::ip::address_v4::loopback(), j2l->GetListenPort()});

        active_devices.clear();
        provider->NotifyRefresh(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (!left_out->IsVibrationEnabled() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        CHECK(left_out->IsVibrationEnabled());
        CHECK_FALSE(right_out->IsVibrationEnabled());
        CHECK_FALSE(left_out->HoldsVibration(Common::Input::VibrationSide::Left));
        CHECK(left_out->SetVibration({
                  .low_amplitude = 0.5f,
                  .low_frequency = 160.0f,
                  .high_amplitude = 0.5f,
                  .high_frequency = 320.0f,
                  .type = Common::Input::VibrationAmplificationType::Linear,
                  .side = Common::Input::VibrationSide::Left,
              }) == Common::Input::DriverResult::Success);
        CHECK(left_out->HoldsVibration(Common::Input::VibrationSide::Left));
    }
}

TEST_CASE("InputFromAnalog and InputFromTrigger implement thread-safe ForceUpdate",
          "[input_common][any_device][input_poller]") {
    constexpr const char* PollerEngineName = "poller_force_update_test";
    constexpr const char* TestAnyEngine = "any_poller_force_test";

    auto poller_engine = std::make_shared<TestPollerEngine>(PollerEngineName);
    Common::Input::RegisterInputFactory(PollerEngineName,
                                        std::make_shared<InputCommon::InputFactory>(poller_engine));

    const PadIdentifier pad_id{
        .guid = Common::UUID{"00000000-0000-0000-0000-000000000099"},
        .port = 0,
        .pad = 0,
    };

    // Pre-populate already-held SDL analog trigger (axis 4 = 0.85) and GC trigger (axis 5 = 0.70, button 1 = true)
    poller_engine->PublishAxis(pad_id, 4, 0.85f);
    poller_engine->PublishAxis(pad_id, 5, 0.70f);
    poller_engine->PublishButton(pad_id, 1, true);

    std::vector<Common::ParamPackage> active_devices;
    auto provider = std::make_shared<InputCommon::AnyDeviceProvider>();
    provider->get_devices = [&] { return active_devices; };
    provider->is_controller = [](const Common::ParamPackage&) { return true; };
    provider->get_button_mapping = [&](const Common::ParamPackage& dev) {
        InputCommon::ButtonMapping map;
        if (dev.Get("kind", "") == "sdl_analog") {
            map[Settings::NativeButton::ZL] = Common::ParamPackage{
                {"engine", PollerEngineName},
                {"guid", pad_id.guid.RawString()},
                {"port", "0"},
                {"axis", "4"},
                {"threshold", "0.5"},
            };
        } else if (dev.Get("kind", "") == "gc_trigger") {
            map[Settings::NativeButton::ZR] = Common::ParamPackage{
                {"engine", PollerEngineName},
                {"guid", pad_id.guid.RawString()},
                {"port", "0"},
                {"button", "1"},
                {"axis", "5"},
                {"threshold", "0.5"},
                {"range", "1.0"},
            };
        }
        return map;
    };
    provider->get_analog_mapping = [](const Common::ParamPackage&) {
        return InputCommon::AnalogMapping{};
    };
    provider->get_motion_mapping = [](const Common::ParamPackage&) {
        return InputCommon::MotionMapping{};
    };
    provider->NotifyRefresh(true);

    Common::Input::RegisterInputFactory(TestAnyEngine,
                                        std::make_shared<InputCommon::AnyInputFactory>(provider));
    SCOPE_EXIT {
        provider->Invalidate();
        Common::Input::UnregisterInputFactory(TestAnyEngine);
        Common::Input::UnregisterInputFactory(PollerEngineName);
    };

    // 1. Direct InputFromAnalog ForceUpdate
    auto analog_dev = Common::Input::CreateInputDevice(Common::ParamPackage{
        {"engine", PollerEngineName},
        {"guid", pad_id.guid.RawString()},
        {"port", "0"},
        {"axis", "4"},
        {"threshold", "0.5"},
    });
    REQUIRE(analog_dev);
    int analog_events = 0;
    float latest_analog_raw = 0.0f;
    analog_dev->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
        REQUIRE(status.type == Common::Input::InputType::Analog);
        ++analog_events;
        latest_analog_raw = status.analog_status.raw_value;
    }});
    analog_dev->ForceUpdate();
    CHECK(analog_events == 1);
    CHECK_THAT(latest_analog_raw, Catch::Matchers::WithinAbs(0.85f, 1e-5f));
    // Re-publishing identical value must not re-fire OnChange because ForceUpdate updated last_axis_value
    poller_engine->PublishAxis(pad_id, 4, 0.85f);
    CHECK(analog_events == 1);

    // 2. Direct InputFromTrigger ForceUpdate
    auto trigger_dev = Common::Input::CreateInputDevice(Common::ParamPackage{
        {"engine", PollerEngineName},
        {"guid", pad_id.guid.RawString()},
        {"port", "0"},
        {"button", "1"},
        {"axis", "5"},
        {"threshold", "0.5"},
    });
    REQUIRE(trigger_dev);
    int trigger_events = 0;
    Common::Input::TriggerStatus latest_trigger{};
    trigger_dev->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
        REQUIRE(status.type == Common::Input::InputType::Trigger);
        ++trigger_events;
        latest_trigger = status.trigger_status;
    }});
    trigger_dev->ForceUpdate();
    CHECK(trigger_events == 1);
    CHECK_THAT(latest_trigger.analog.raw_value, Catch::Matchers::WithinAbs(0.70f, 1e-5f));
    CHECK(latest_trigger.pressed.value == true);
    poller_engine->PublishAxis(pad_id, 5, 0.70f);
    CHECK(trigger_events == 1);

    // 3. Hot-plugging held SDL analog trigger & GC trigger into AnyInputDevice samples them immediately
    auto any_zl = Common::Input::CreateInputDevice(Common::ParamPackage{
        {"engine", TestAnyEngine},
        {"button", std::to_string(Settings::NativeButton::ZL)},
    });
    auto any_zr = Common::Input::CreateInputDevice(Common::ParamPackage{
        {"engine", TestAnyEngine},
        {"button", std::to_string(Settings::NativeButton::ZR)},
    });
    REQUIRE(any_zl);
    REQUIRE(any_zr);

    bool zl_pressed = false;
    Common::Input::CallbackStatus zr_status{};
    any_zl->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
        zl_pressed = Core::HID::TransformToButton(status).value;
    }});
    any_zr->SetCallback({.on_change = [&](const Common::Input::CallbackStatus& status) {
        zr_status = status;
    }});

    active_devices = {
        Common::ParamPackage{
            {"engine", PollerEngineName}, {"guid", "sdl_pad"}, {"port", "0"}, {"kind", "sdl_analog"}},
        Common::ParamPackage{
            {"engine", PollerEngineName}, {"guid", "gc_pad"}, {"port", "1"}, {"kind", "gc_trigger"}},
    };
    provider->NotifyRefresh(true);

    CHECK(zl_pressed == true);
    CHECK(zr_status.type == Common::Input::InputType::Trigger);
    CHECK_THAT(zr_status.trigger_status.analog.raw_value, Catch::Matchers::WithinAbs(0.70f, 1e-5f));
    CHECK(zr_status.trigger_status.pressed.value == true);
}
