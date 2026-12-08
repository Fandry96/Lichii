// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include "common/input.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "common/settings_input.h"
#include "hid_core/frontend/input_converter.h"
#include "input_common/main.h"
#include "lichii/channel/pad_reader.h"

namespace Channel {

struct PadReader::Device {
    Pad pad;
    std::vector<std::unique_ptr<Common::Input::InputDevice>> inputs;
};

namespace {

// The buttons the menu uses, with their bit in Core::HID::NpadButton.
constexpr std::array<std::pair<Settings::NativeButton::Values, int>, 16> MenuButtons{{
    {Settings::NativeButton::A, 0},
    {Settings::NativeButton::B, 1},
    {Settings::NativeButton::X, 2},
    {Settings::NativeButton::Y, 3},
    {Settings::NativeButton::LStick, 4},
    {Settings::NativeButton::RStick, 5},
    {Settings::NativeButton::L, 6},
    {Settings::NativeButton::R, 7},
    {Settings::NativeButton::ZL, 8},
    {Settings::NativeButton::ZR, 9},
    {Settings::NativeButton::Plus, 10},
    {Settings::NativeButton::Minus, 11},
    {Settings::NativeButton::DLeft, 12},
    {Settings::NativeButton::DUp, 13},
    {Settings::NativeButton::DRight, 14},
    {Settings::NativeButton::DDown, 15},
}};

bool IsPadEngine(const std::string& engine) {
    return engine == "sdl" || engine == "joycon";
}

// A binding the player's mapping may put on this device's reader: one this device (or a member
// of its pair) supplies, or none at all (the player left it unbound). A binding read from another
// pad or the keyboard stays with that device, and this one keeps its driver's own.
bool BelongsTo(const Common::ParamPackage& binding, const Common::ParamPackage& device) {
    const std::string engine = binding.Get("engine", "");
    if (engine.empty()) {
        return true;
    }
    const std::string guid = binding.Get("guid", "");
    const std::string guid2 = device.Get("guid2", "");
    return engine == device.Get("engine", "") && binding.Get("port", 0) == device.Get("port", 0) &&
           (guid == device.Get("guid", "") || (!guid2.empty() && guid == guid2));
}

// As BelongsTo, for a stick too: one built from buttons (analog_from_button) is this device's
// when each of its bound parts is, and at least one is bound. A part on another device keeps the
// whole stick off this reader, so another pad's buttons never move this one's stick.
bool StickBelongsTo(const Common::ParamPackage& binding, const Common::ParamPackage& device) {
    if (binding.Get("engine", "") != "analog_from_button") {
        return BelongsTo(binding, device);
    }
    bool any = false;
    for (const char* name : {"up", "down", "left", "right", "modifier"}) {
        const std::string part = binding.Get(name, "");
        if (part.empty() || part == "[empty]") {
            continue;
        }
        const Common::ParamPackage button(part);
        if (button.Get("engine", "").empty()) {
            continue;
        }
        if (!BelongsTo(button, device)) {
            return false;
        }
        any = true;
    }
    return any;
}

// The player whose Controls mapping uses this device, or nullptr: the first whose A it supplies,
// else the first with another menu button or stick on it (A left unbound, say). A Joy-Con pair
// is listed with its left Joy-Con as guid and its right as guid2, where a pair's A is.
const Settings::PlayerInput* MappingFor(const Common::ParamPackage& device) {
    const auto on_device = [&](const std::string& binding) {
        const Common::ParamPackage param(binding);
        return !param.Get("engine", "").empty() && StickBelongsTo(param, device);
    };
    const auto& players = Settings::values.players.GetValue();
    for (const auto& player : players) {
        if (player.connected && on_device(player.buttons[Settings::NativeButton::A])) {
            return &player;
        }
    }
    for (const auto& player : players) {
        if (!player.connected) {
            continue;
        }
        const bool button = std::any_of(MenuButtons.begin(), MenuButtons.end(), [&](const auto& b) {
            return on_device(player.buttons[b.first]);
        });
        if (button || on_device(player.analogs[Settings::NativeAnalog::LStick]) ||
            on_device(player.analogs[Settings::NativeAnalog::RStick])) {
            return &player;
        }
    }
    return nullptr;
}

// Changes when the device or its mapping changes, so the inputs are made again.
std::string KeyOf(const Common::ParamPackage& device) {
    std::string key = device.Get("engine", "") + '|' + device.Get("guid", "") + '|' +
                      device.Get("guid2", "") + '|' + std::to_string(device.Get("port", 0));
    if (const auto* player = MappingFor(device)) {
        for (const auto& [native, bit] : MenuButtons) {
            key += '|' + player->buttons[native];
        }
        key += '|' + player->analogs[Settings::NativeAnalog::LStick] + '|' +
               player->analogs[Settings::NativeAnalog::RStick];
    }
    return key;
}

} // namespace

PadReader::PadReader(InputCommon::InputSubsystem* input_) : input(input_) {}

const PadReader::Pad* PadReader::PairOf(const Pad& pad, const std::vector<Pad>& pads) {
    if (!pad.guid2.empty()) {
        return nullptr;
    }
    const auto it = std::find_if(pads.begin(), pads.end(), [&](const Pad& pair) {
        return !pair.guid2.empty() && pair.port == pad.port &&
               (pair.guid == pad.guid || pair.guid2 == pad.guid);
    });
    return it == pads.end() ? nullptr : &*it;
}

PadReader::~PadReader() {
    // Drop the inputs before the states their callbacks write to.
    for (auto& device : devices) {
        device->inputs.clear();
    }
}

void PadReader::Clear() {
    std::vector<std::unique_ptr<Device>> old;
    {
        std::scoped_lock lock{mutex};
        old.swap(devices);
        keys.clear();
    }
    // As in the destructor: the inputs go before the states their callbacks write to.
    for (auto& device : old) {
        device->inputs.clear();
    }
}

void PadReader::Refresh() {
    if (input == nullptr) {
        return;
    }
    std::vector<Common::ParamPackage> found;
    std::vector<std::string> found_keys;
    for (const auto& device : input->GetInputDevices()) {
        if (IsPadEngine(device.Get("engine", "")) && device.Has("guid")) {
            found.push_back(device);
            found_keys.push_back(KeyOf(device));
        }
    }
    if (found_keys == keys) {
        return;
    }

    std::vector<std::unique_ptr<Device>> next;
    for (const auto& params : found) {
        auto device = std::make_unique<Device>();
        Device* state = device.get();
        state->pad.guid = params.Get("guid", "");
        state->pad.guid2 = params.Get("guid2", "");
        state->pad.port = params.Get("port", 0);
        state->pad.params = params.Serialize();

        // The menu follows the buttons set in Settings > Controls for this controller, and the
        // driver's own layout for one that no player uses.
        const Settings::PlayerInput* mapping = MappingFor(params);
        auto buttons = input->GetButtonMappingForDevice(params);
        auto analogs = input->GetAnalogMappingForDevice(params);
        if (mapping != nullptr) {
            for (const auto& [native, bit] : MenuButtons) {
                Common::ParamPackage binding(mapping->buttons[native]);
                if (BelongsTo(binding, params)) {
                    buttons.insert_or_assign(native, std::move(binding));
                }
            }
            for (const auto native : {Settings::NativeAnalog::LStick, Settings::NativeAnalog::RStick}) {
                Common::ParamPackage binding(mapping->analogs[native]);
                if (StickBelongsTo(binding, params)) {
                    analogs.insert_or_assign(native, std::move(binding));
                }
            }
        }
        for (const auto& [native, bit] : MenuButtons) {
            const auto it = buttons.find(native);
            if (it == buttons.end() || it->second.Get("engine", "").empty()) {
                continue;
            }
            auto button = Common::Input::CreateInputDevice(it->second);
            if (!button) {
                continue;
            }
            const u64 mask = 1ULL << bit;
            button->SetCallback({[this, state, mask](const Common::Input::CallbackStatus& status) {
                const bool down = Core::HID::TransformToButton(status).value;
                std::scoped_lock lock{mutex};
                state->pad.buttons = down ? (state->pad.buttons | mask) : (state->pad.buttons & ~mask);
            }});
            state->inputs.push_back(std::move(button));
        }

        for (const auto native : {Settings::NativeAnalog::LStick, Settings::NativeAnalog::RStick}) {
            const auto it = analogs.find(native);
            if (it == analogs.end() || it->second.Get("engine", "").empty()) {
                continue;
            }
            auto stick = Common::Input::CreateInputDevice(it->second);
            if (!stick) {
                continue;
            }
            const bool left = native == Settings::NativeAnalog::LStick;
            stick->SetCallback({[this, state, left](const Common::Input::CallbackStatus& status) {
                const auto value = Core::HID::TransformToStick(status);
                std::scoped_lock lock{mutex};
                (left ? state->pad.left_x : state->pad.right_x) = value.x.value;
                (left ? state->pad.left_y : state->pad.right_y) = value.y.value;
            }});
            state->inputs.push_back(std::move(stick));
        }

        // Asking for the motion mapping also switches the controller's gyro on.
        const auto motions = input->GetMotionMappingForDevice(params);
        for (const auto native : {Settings::NativeMotion::MotionRight,
                                  Settings::NativeMotion::MotionLeft}) {
            const auto it = motions.find(native);
            if (it == motions.end()) {
                continue;
            }
            auto motion = Common::Input::CreateInputDevice(it->second);
            if (!motion) {
                continue;
            }
            motion->SetCallback({[this, state](const Common::Input::CallbackStatus& status) {
                if (status.type != Common::Input::InputType::Motion) {
                    return;
                }
                const auto value = Core::HID::TransformToMotion(status);
                std::scoped_lock lock{mutex};
                // Same axes as the emulated controller: x is pitch, z is yaw, in turns/s.
                state->pad.pitch = value.gyro.x.value;
                state->pad.yaw = value.gyro.z.value;
                if (std::abs(value.gyro.x.value) + std::abs(value.gyro.y.value) +
                        std::abs(value.gyro.z.value) >
                    1e-5f) {
                    state->pad.has_gyro = true;
                }
            }});
            state->inputs.push_back(std::move(motion));
            break; // One sensor is enough to point with.
        }
        next.push_back(std::move(device));
    }

    std::vector<std::unique_ptr<Device>> old;
    {
        std::scoped_lock lock{mutex};
        old = std::exchange(devices, std::move(next));
        keys = std::move(found_keys);
    }
    for (auto& device : old) {
        device->inputs.clear();
    }
}

std::vector<PadReader::Pad> PadReader::Snapshot() const {
    std::scoped_lock lock{mutex};
    std::vector<Pad> pads;
    pads.reserve(devices.size());
    for (const auto& device : devices) {
        pads.push_back(device->pad);
    }
    return pads;
}

} // namespace Channel
