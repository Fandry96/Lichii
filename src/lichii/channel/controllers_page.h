// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <map>
#include <memory>
#include <string>

#include <QElapsedTimer>
#include <QTimer>
#include <QWidget>

#include "common/common_types.h"

class ControllerNavigation;

namespace Common::Input {
class OutputDevice;
}
namespace Core::HID {
class HIDCore;
}
namespace InputCommon {
class InputSubsystem;
}

namespace Channel {

class PadReader;

// The Controllers page of the Channel home: eight player cards in two rows, each in its player's
// colour. A controller that presses a button here joins as the next player (taking over player 1
// from the keyboard), Enter on the keyboard connects a selected free player as the keyboard, a
// card can be disconnected or connected, and two players swap places by picking one card and then
// the other (or with L and R on the picked card). Changes go straight to the player settings and
// the emulated controllers, the same store the input settings use.
class ControllersPage final : public QWidget {
    Q_OBJECT

public:
    ControllersPage(Core::HID::HIDCore& hid_core, InputCommon::InputSubsystem* input,
                    QWidget* parent);
    ~ControllersPage() override;

    // Players can't be rearranged while a game runs or is suspended.
    void SetEditable(bool editable);

    // Gives a player the controller described (as the input subsystem lists it), mapped the
    // driver's way, and connects it. False when the controller has no mapping.
    static bool MapPad(int slot, const std::string& device_params,
                       InputCommon::InputSubsystem* input);
    // Connects a player as the keyboard, with the default keys unless it already uses it.
    static void MapKeyboard(int slot);
    // Player 1 and the handheld are one player. Once player 1 is connected the handheld lets go
    // of it, as Settings > Controls does when player 1 leaves Handheld. True if it did.
    static bool ReleaseHandheld(Core::HID::HIDCore& hid);

signals:
    void Changed();
    void Closed();
    void InputSettingsRequested();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void leaveEvent(QEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    enum class Action { Connection, Settings, Find, Done, Count };

    struct Rumble {
        std::unique_ptr<Common::Input::OutputDevice> device;
        qint64 until = 0;  // -1 keeps going until stopped.
        qint64 resend = 0; // Pads stop by themselves after a while, so it is sent again.
    };

    QRectF CardRect(int player) const;
    QRectF ActionRect(int action) const;
    int CardAt(QPoint position) const;
    int ActionAt(QPoint position) const;
    void Pick(int player);
    void Shift(int direction);
    void ToggleConnection(int player);
    void RunAction(int action);
    // A click (or the pointer's A) on a player: selects it ready to swap, or swaps with the
    // one already selected.
    void ClickCard(int card);
    void Apply(std::initializer_list<int> players);
    // Controllers pressing a button join; rumbles are kept going or stopped.
    void PollPads();
    void Join(const std::string& device_params);
    void ConnectKeyboard(int player);
    // Rumbles the controller of the device described (engine, guid and port) for duration ms, or
    // until StopRumble when duration is negative.
    // False when the controller has no rumble output, or with must_vibrate, no motor.
    bool StartRumble(const std::string& device_params, qint64 duration,
                     bool must_vibrate = false);
    void StopRumble(const std::string& device_params);
    void ToggleFind();
    void StopFind();
    // The engine, guid and port of the controller a player uses; empty for the keyboard.
    static std::string DeviceOf(int player);

    Core::HID::HIDCore& hid_core;
    InputCommon::InputSubsystem* input;
    std::unique_ptr<PadReader> pads;
    QTimer pad_timer;
    QElapsedTimer clock;
    int pad_refresh_ticks = 0;
    bool pads_primed = false;
    std::map<std::string, u64> pad_buttons; // Last buttons of each pad, by device.
    std::map<std::string, Rumble> rumbles;
    std::string finding;         // Device being searched for; empty when not searching.
    int finding_player = -1;
    qint64 quiet_until = 0;      // A press that joined a pad doesn't also press the focus.
    int selected = 0;      // Card with the focus.
    int action = -1;       // >= 0 while focus is on the buttons below.
    int picked = -1;       // Card waiting for a second pick to swap with.
    int hover_card = -1;   // Under the mouse or pointer; only highlighted, not selected.
    int hover_action = -1;
    bool pointer_aim = false; // The mouse or pointer moved since the last d-pad or arrow key.
    int focus_player = -1; // Pointer that moved the focus last, for the highlight colour.
    bool editable = true;
};

} // namespace Channel
