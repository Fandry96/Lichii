// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>

#include <QKeyEvent>
#include <QObject>

#include "common/common_types.h"
#include "common/input.h"
#include "common/settings_input.h"

namespace Core::HID {
using ButtonValues = std::array<Common::Input::ButtonStatus, Settings::NativeButton::NumButtons>;
using SticksValues = std::array<Common::Input::StickStatus, Settings::NativeAnalog::NumAnalogs>;
enum class ControllerTriggerType;
enum class NpadStyleIndex : u8;
class EmulatedController;
class HIDCore;
} // namespace Core::HID

class ControllerNavigation : public QObject {
    Q_OBJECT

public:
    explicit ControllerNavigation(Core::HID::HIDCore& hid_core, QWidget* parent = nullptr);
    ~ControllerNavigation();

    /// Disables events from the emulated controller
    void UnloadController();

    /// Reads player 1's and the handheld's controllers only while their records in
    /// Settings::values.players are connected. Off by default: both are read whatever their state.
    void SetConnectedOnly(bool connected_only_);

    /// The button that presses Enter for a controller of this type, as ControllerUpdateButton
    /// maps it: A, or the button a single Joy-Con held sideways uses. NumButtons for a type
    /// that presses no Enter.
    static Settings::NativeButton::Values EnterButton(Core::HID::NpadStyleIndex type);

    /// Where a record's stick points for the navigation, when that isn't the emulated stick: the
    /// record in Settings::values.players (0 for player 1, 8 for the handheld) and the native
    /// stick. Empty to use the emulated stick as it is. Called while an input engine delivers.
    using StickReader = std::function<std::optional<Common::Input::StickStatus>(std::size_t record,
                                                                                std::size_t stick)>;
    /// Reads the records' sticks through `reader` from now on; none reads the emulated ones.
    void SetStickReader(StickReader reader);

    /// The `input` TriggerKeyboardEventFrom gives for a key a stick sent: the native stick and the
    /// direction it is held in (0 up, 1 down, 2 left, 3 right, as
    /// Channel::Players::StickDirection).
    static constexpr int StickInput(std::size_t stick, int direction) {
        return Settings::NativeButton::NumButtons + static_cast<int>(stick) * 4 + direction;
    }

signals:
    void TriggerKeyboardEvent(Qt::Key key);
    /// Sent with each TriggerKeyboardEvent, saying where the key came from: `input` is the
    /// native button, or StickInput for a stick; `records` has bit 0 set when player 1's record
    /// held it and bit 1 when the handheld's did.
    void TriggerKeyboardEventFrom(Qt::Key key, int input, int records);

private:
    void TriggerButton(Settings::NativeButton::Values native_button, Qt::Key key);
    void Send(Qt::Key key, int input, int records);
    void ControllerUpdateEvent(Core::HID::ControllerTriggerType type);

    void ControllerUpdateButton();

    void ControllerUpdateStick();

    bool ReadsPlayer1() const;
    bool ReadsHandheld(bool sticks) const;

    StickReader stick_reader;
    Core::HID::ButtonValues button_values{};
    // Which records held each button (bit 0 player 1's, bit 1 the handheld's), for Send.
    std::array<int, Settings::NativeButton::NumButtons> button_records{};
    // Player 1's and the handheld's buttons and sticks at the last update, read or not: one a
    // record already held when it came to be read isn't pressed.
    std::array<std::array<bool, Settings::NativeButton::NumButtons>, 2> record_buttons{};
    std::array<Core::HID::SticksValues, 2> record_sticks{};

    int player1_callback_key{};
    int handheld_callback_key{};
    bool is_controller_set{};
    std::atomic<bool> connected_only{false};
    mutable std::mutex mutex;
    Core::HID::EmulatedController* player1_controller;
    Core::HID::EmulatedController* handheld_controller;
};
