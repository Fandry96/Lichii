// SPDX-License-Identifier: GPL-3.0-or-later

#include <map>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/input.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/button_bindings.h"
#include "hid_core/frontend/emulated_controller.h"

namespace {

using Core::HID::EmulatedController;
using Core::HID::NpadIdType;

constexpr auto ButtonA = Settings::NativeButton::A;

class TestButton final : public Common::Input::InputDevice {
public:
    TestButton(bool inverted_, bool toggle_, bool turbo_ = false)
        : inverted{inverted_}, toggle{toggle_}, turbo{turbo_} {}

    void Press(bool pressed) {
        TriggerOnChange({
            .type = Common::Input::InputType::Button,
            .button_status =
                {.value = pressed, .inverted = inverted, .toggle = toggle, .turbo = turbo},
        });
    }

    void Tap() {
        Press(true);
        Press(false);
    }

private:
    bool inverted;
    bool toggle;
    bool turbo;
};

class TestButtonFactory final : public Common::Input::Factory<Common::Input::InputDevice> {
public:
    std::unique_ptr<Common::Input::InputDevice> Create(
        const Common::ParamPackage& params) override {
        auto device = std::make_unique<TestButton>(params.Get("inverted", false) != 0,
                                                   params.Get("toggle", false) != 0,
                                                   params.Get("turbo", false) != 0);
        // Battery, colour and other devices are also made from button A's params; the button
        // device is made first.
        devices.emplace(params.Get("id", 0), device.get());
        return device;
    }

    std::map<int, TestButton*> devices;
};

struct TestSetup {
    TestSetup() : saved{Settings::values.players.GetValue()[0]} {
        Common::Input::RegisterInputFactory("test_button", factory);
        auto& player = Settings::values.players.GetValue()[0];
        player.connected = true;
        player.controller_type = Settings::ControllerType::ProController;
    }
    ~TestSetup() {
        Common::Input::UnregisterInputFactory("test_button");
        Settings::values.players.GetValue()[0] = saved;
    }

    void BindA(const std::string& alt, bool toggle = false) {
        Common::ParamPackage param{{"engine", "test_button"}, {"id", "1"}};
        if (toggle) {
            param.Set("toggle", true);
        }
        if (!alt.empty()) {
            param.Set("alt", alt);
        }
        Settings::values.players.GetValue()[0].buttons[ButtonA] = param.Serialize();
    }

    std::shared_ptr<TestButtonFactory> factory = std::make_shared<TestButtonFactory>();
    Settings::PlayerInput saved;
};

std::string SecondBinding(bool inverted = false) {
    Common::ParamPackage param{{"engine", "test_button"}, {"id", "2"}};
    if (inverted) {
        param.Set("inverted", true);
    }
    return param.Serialize();
}

bool PressedA(const EmulatedController& controller) {
    return controller.GetButtonsValues()[ButtonA].value;
}

} // namespace

TEST_CASE("Either binding presses a button with a second binding", "[hid][emulated_controller]") {
    TestSetup setup;
    setup.BindA(SecondBinding());
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    auto& first = *setup.factory->devices.at(1);
    auto& second = *setup.factory->devices.at(2);
    REQUIRE_FALSE(PressedA(controller));

    second.Press(true);
    REQUIRE(PressedA(controller));
    second.Press(false);
    REQUIRE_FALSE(PressedA(controller));

    first.Press(true);
    REQUIRE(PressedA(controller));

    // Releasing one binding keeps the button pressed while the other is held.
    second.Press(true);
    first.Press(false);
    REQUIRE(PressedA(controller));
    second.Press(false);
    REQUIRE_FALSE(PressedA(controller));
}

TEST_CASE("A second binding keeps its own inversion", "[hid][emulated_controller]") {
    TestSetup setup;
    setup.BindA(SecondBinding(true));
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    auto& second = *setup.factory->devices.at(2);
    second.Press(false);
    REQUIRE(PressedA(controller));
    second.Press(true);
    REQUIRE_FALSE(PressedA(controller));
}

TEST_CASE("A button without a second binding has one device", "[hid][emulated_controller]") {
    TestSetup setup;
    setup.BindA({});
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    REQUIRE(setup.factory->devices.size() == 1);
    setup.factory->devices.at(1)->Press(true);
    REQUIRE(PressedA(controller));
}

TEST_CASE("A toggle binding stays toggled while the other binding is tapped",
          "[hid][emulated_controller]") {
    TestSetup setup;
    setup.BindA(SecondBinding(), true);
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    auto& first = *setup.factory->devices.at(1);
    auto& second = *setup.factory->devices.at(2);
    // Real devices report their state when the controller loads.
    first.Press(false);

    second.Press(true);
    REQUIRE(PressedA(controller));
    second.Press(false);
    REQUIRE_FALSE(PressedA(controller));

    first.Tap();
    REQUIRE(PressedA(controller));
    second.Tap();
    REQUIRE(PressedA(controller));
    first.Tap();
    REQUIRE_FALSE(PressedA(controller));
}

TEST_CASE("Mapped devices include a second binding's device", "[hid][emulated_controller]") {
    TestSetup setup;
    setup.BindA(Common::ParamPackage{{"engine", "other_button"}, {"id", "2"}}.Serialize());
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    bool found = false;
    for (const auto& device : controller.GetMappedDevices()) {
        found = found || device.Get("engine", "") == "other_button";
    }
    REQUIRE(found);
}

TEST_CASE("Three and four bindings follow OR press and release semantics",
          "[hid][emulated_controller]") {
    TestSetup setup;
    Common::ParamPackage param{{"engine", "test_button"}, {"id", "1"}};
    REQUIRE(Core::HID::AppendExtraButtonBinding(
        param, Common::ParamPackage{{"engine", "test_button"}, {"id", "2"}}));
    REQUIRE(Core::HID::AppendExtraButtonBinding(
        param, Common::ParamPackage{{"engine", "test_button"}, {"id", "3"}}));
    REQUIRE(Core::HID::AppendExtraButtonBinding(
        param, Common::ParamPackage{{"engine", "test_button"}, {"id", "4"}}));
    Settings::values.players.GetValue()[0].buttons[ButtonA] = param.Serialize();

    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    auto& b1 = *setup.factory->devices.at(1);
    auto& b2 = *setup.factory->devices.at(2);
    auto& b3 = *setup.factory->devices.at(3);
    auto& b4 = *setup.factory->devices.at(4);
    REQUIRE_FALSE(PressedA(controller));

    b3.Press(true);
    REQUIRE(PressedA(controller));
    b3.Press(false);
    REQUIRE_FALSE(PressedA(controller));

    b4.Press(true);
    REQUIRE(PressedA(controller));
    b1.Press(true);
    b2.Press(true);
    b4.Press(false);
    REQUIRE(PressedA(controller));
    b1.Press(false);
    REQUIRE(PressedA(controller));
    b2.Press(false);
    REQUIRE_FALSE(PressedA(controller));
}

TEST_CASE("Independent inversion, toggle, and turbo work across 3+ bindings",
          "[hid][emulated_controller]") {
    TestSetup setup;
    Common::ParamPackage primary{{"engine", "test_button"}, {"id", "1"}, {"turbo", "1"}};
    Common::ParamPackage extra2{{"engine", "test_button"}, {"id", "2"}, {"toggle", "1"}};
    Common::ParamPackage extra3{{"engine", "test_button"}, {"id", "3"}, {"inverted", "1"}};
    Common::ParamPackage extra4{{"engine", "test_button"}, {"id", "4"}, {"turbo", "1"}};
    const std::vector<Common::ParamPackage> extras{extra2, extra3, extra4};
    Core::HID::SetExtraButtonBindings(primary, extras);
    Settings::values.players.GetValue()[0].buttons[ButtonA] = primary.Serialize();

    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    auto& b1 = *setup.factory->devices.at(1);
    auto& b2 = *setup.factory->devices.at(2);
    auto& b3 = *setup.factory->devices.at(3);
    auto& b4 = *setup.factory->devices.at(4);

    // Hold inverted b3 physically pressed so its logical state is released.
    b3.Press(true);
    b1.Press(false);
    b2.Press(false);
    b4.Press(false);
    REQUIRE_FALSE(PressedA(controller));
    REQUIRE_FALSE(controller.GetButtonsValues()[ButtonA].turbo);

    // Only turbo bindings pressed -> turbo is active.
    b1.Press(true);
    REQUIRE(PressedA(controller));
    REQUIRE(controller.GetButtonsValues()[ButtonA].turbo);
    b4.Press(true);
    REQUIRE(PressedA(controller));
    REQUIRE(controller.GetButtonsValues()[ButtonA].turbo);

    // Toggling on a non-turbo binding disables turbo while pressed.
    b2.Tap();
    REQUIRE(PressedA(controller));
    REQUIRE_FALSE(controller.GetButtonsValues()[ButtonA].turbo);

    // Releasing both turbo bindings keeps button pressed via toggled b2.
    b1.Press(false);
    b4.Press(false);
    REQUIRE(PressedA(controller));
    REQUIRE_FALSE(controller.GetButtonsValues()[ButtonA].turbo);

    // Toggling b2 off releases the button.
    b2.Tap();
    REQUIRE_FALSE(PressedA(controller));

    // Releasing inverted b3 presses the button without turbo.
    b3.Press(false);
    REQUIRE(PressedA(controller));
    REQUIRE_FALSE(controller.GetButtonsValues()[ButtonA].turbo);

    // Pressing turbo b1 alongside non-turbo inverted b3 keeps turbo off.
    b1.Press(true);
    REQUIRE(PressedA(controller));
    REQUIRE_FALSE(controller.GetButtonsValues()[ButtonA].turbo);

    // Re-pressing inverted b3 leaves only turbo b1 pressed -> turbo turns back on.
    b3.Press(true);
    REQUIRE(PressedA(controller));
    REQUIRE(controller.GetButtonsValues()[ButtonA].turbo);
}

TEST_CASE("Mapped devices include devices from alt, alt2, and alt3",
          "[hid][emulated_controller]") {
    TestSetup setup;
    Common::ParamPackage param{{"engine", "test_button"}, {"id", "1"}};
    REQUIRE(Core::HID::AppendExtraButtonBinding(
        param, Common::ParamPackage{{"engine", "engine_alt1"}, {"id", "2"}}));
    REQUIRE(Core::HID::AppendExtraButtonBinding(
        param, Common::ParamPackage{{"engine", "engine_alt2"}, {"id", "3"}}));
    REQUIRE(Core::HID::AppendExtraButtonBinding(
        param, Common::ParamPackage{{"engine", "engine_alt3"}, {"id", "4"}}));
    Settings::values.players.GetValue()[0].buttons[ButtonA] = param.Serialize();

    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    bool found_alt1 = false;
    bool found_alt2 = false;
    bool found_alt3 = false;
    for (const auto& device : controller.GetMappedDevices()) {
        const auto engine = device.Get("engine", "");
        found_alt1 = found_alt1 || engine == "engine_alt1";
        found_alt2 = found_alt2 || engine == "engine_alt2";
        found_alt3 = found_alt3 || engine == "engine_alt3";
    }
    REQUIRE(found_alt1);
    REQUIRE(found_alt2);
    REQUIRE(found_alt3);
}

TEST_CASE("Button binding helpers parse, compact, cap, strip, and flatten legacy alt",
          "[hid][emulated_controller]") {
    // Strict key parsing.
    REQUIRE(Core::HID::ParseExtraButtonBindingIndex("alt") == 0);
    REQUIRE(Core::HID::ParseExtraButtonBindingIndex("alt2") == 1);
    REQUIRE(Core::HID::ParseExtraButtonBindingIndex("alt15") == 14);
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("alt0").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("alt1").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("alt02").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("alt-2").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("alt+2").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("alt2x").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("alt16").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("ALT2").has_value());
    REQUIRE_FALSE(Core::HID::ParseExtraButtonBindingIndex("other").has_value());

    // Append, sparse hole compaction, removal, strip, and clear.
    Common::ParamPackage param{{"engine", "test_button"}, {"id", "1"}};
    param.Set("alt2", Common::ParamPackage{{"engine", "test_button"}, {"id", "2"}}.Serialize());
    param.Set("alt3", Common::ParamPackage{{"engine", "test_button"}, {"id", "3"}}.Serialize());
    REQUIRE(Core::HID::HasExtraButtonBindings(param));
    REQUIRE(Core::HID::GetExtraButtonBindings(param).size() == 2);

    REQUIRE_FALSE(Core::HID::RemoveExtraButtonBinding(param, 5));
    REQUIRE(Core::HID::RemoveExtraButtonBinding(param, 0));
    REQUIRE(param.Has("alt"));
    REQUIRE_FALSE(param.Has("alt2"));
    REQUIRE_FALSE(param.Has("alt3"));
    REQUIRE(Common::ParamPackage{param.Get("alt", "")}.Get("id", 0) == 3);

    const auto primary = Core::HID::StripExtraButtonBindings(param);
    REQUIRE(primary.Get("id", 0) == 1);
    REQUIRE_FALSE(Core::HID::HasExtraButtonBindings(primary));

    Core::HID::ClearExtraButtonBindings(param);
    REQUIRE_FALSE(Core::HID::HasExtraButtonBindings(param));
    REQUIRE(param.Get("id", 0) == 1);

    // Enforce MaxExtraButtonBindings cap.
    for (std::size_t i = 0; i < Core::HID::MaxExtraButtonBindings; ++i) {
        REQUIRE(Core::HID::AppendExtraButtonBinding(
            param, Common::ParamPackage{{"engine", "test_button"}, {"id", std::to_string(i + 2)}}));
    }
    REQUIRE_FALSE(Core::HID::AppendExtraButtonBinding(
        param, Common::ParamPackage{{"engine", "test_button"}, {"id", "99"}}));
    REQUIRE(Core::HID::GetExtraButtonBindings(param).size() == Core::HID::MaxExtraButtonBindings);
    REQUIRE(param.Has("alt"));
    REQUIRE(param.Has("alt15"));

    // Flatten legacy nested alt inside alt.
    Common::ParamPackage inner{{"engine", "test_button"}, {"id", "3"}};
    Common::ParamPackage middle{{"engine", "test_button"}, {"id", "2"}};
    middle.Set("alt", inner.Serialize());
    Common::ParamPackage legacy{{"engine", "test_button"}, {"id", "1"}};
    legacy.Set("alt", middle.Serialize());

    const auto flattened = Core::HID::GetExtraButtonBindings(legacy);
    REQUIRE(flattened.size() == 2);
    REQUIRE(flattened[0].Get("id", 0) == 2);
    REQUIRE(flattened[1].Get("id", 0) == 3);
    REQUIRE_FALSE(flattened[0].Has("alt"));
    REQUIRE_FALSE(flattened[1].Has("alt"));
}
