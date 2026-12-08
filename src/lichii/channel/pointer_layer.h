// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <QElapsedTimer>
#include <QList>
#include <QPoint>
#include <QPointF>
#include <QPointer>
#include <QTimer>
#include <QVariant>
#include <QWidget>

#include "common/common_types.h"
#include "lichii/channel/pad_reader.h"
#include "lichii/channel/pointer_math.h"

namespace Core::HID {
class HIDCore;
}
namespace InputCommon {
class InputSubsystem;
}

namespace Channel {

// Pointers for up to eight players over Lichii's own screens. Each connected player's gyro
// (or right stick, for controllers without one) moves an arrow in that player's colour. Game
// controllers that are not mapped to a player (a DualSense, say) are read directly and take the
// first free player, or a keyboard player's place; hovering and
// A act through ordinary mouse events on the widget under the dot, so every Channel page works
// with it unchanged. The layer reads no input at all while it is inactive: SetActive follows the
// emulation state, never a page, and is off while a game runs.
class PointerLayer final : public QWidget {
    Q_OBJECT

public:
    static constexpr int MaxPlayers = 8;
    // A widget whose controls change in place (a menu turning into its confirmation) counts its
    // changes in this property: a press aimed before one isn't delivered after it.
    static constexpr const char* MenuRevisionProperty = "channelMenuRevision";

    PointerLayer(Core::HID::HIDCore& hid_core, InputCommon::InputSubsystem* input,
                 QWidget* parent);
    ~PointerLayer() override;

    void SetEmulationState(Pointer::EmulationState state);
    bool IsActive() const {
        return active;
    }

    // Shown only above these widgets (the Channel home and its pages); hidden elsewhere.
    void SetEnabledFor(std::function<bool()> enabled);

    // A press of A by a player on whatever is under their pointer, for tests and the mouse.
    void Click(int player);
    // Whether the player's pointer shows now.
    bool IsShown(int player) const;
    // Where the player's pointer is on screen while it shows.
    std::optional<QPoint> ShownAt(int player) const;
    // The player whose button this layer is sending as a key right now; -1 for any other key
    // (typed, or player 1's A and B through the controller navigation).
    int KeyPlayer() const {
        return key_player;
    }
    // Whether a key the controller navigation made (ControllerNavigation::
    // TriggerKeyboardEventFrom) acts for player 1: not when every record it came from read it
    // through a binding of a controller another player owns, which acts for that player instead.
    static bool NavigationKeyOwned(int input, int records);

signals:
    void ActiveChanged(bool active);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    struct Player {
        bool connected = false;
        bool visible = false;
        bool seen_gyro = false;
        Pointer::Vec position;
        Pointer::Vec velocity;
        std::deque<QPointF> trail;
        QPointer<QWidget> hover_target; // The widget the pointer last hovered.
        u64 buttons = 0;
        // What the controller held, buttons another player owned included: one becoming this
        // player's while held isn't a press.
        u64 held = 0;
        std::string source; // The controller `buttons` came from.
        qint64 recentre_since = -1;
        qint64 last_motion = 0;
        int nav_key = 0;       // Direction held on a directly read pad, for key repeat.
        qint64 nav_next = 0;   // When that direction repeats.
        // The d-pad or stick moved the menu: the gyro pointer is off until neither has been
        // used for 5 seconds and the controller is turned again.
        bool gyro_off = false;
        qint64 last_nav_input = -1000000;
    };

    void SetActive(bool active);
    // Reads pads only while the pointers may show (active, and over a page that has them).
    void UpdateRunning();
    void Poll();
    void Hover(int player);
    // The pointer hides or moves off: the widget it hovered gets a Leave event.
    void LeaveHover(int player);
    // A press a poll saw and where it was aimed: the widget a click (key 0) lands on and where,
    // the widget a key goes to, or with no player (-1) the dialog over the window. `poll` counts
    // the poll that saw it.
    struct Press {
        QPointer<QWidget> target;
        QPointF position;
        int player = -1;
        int key = 0;
        u64 poll = 0;
        QVariant revision; // The target's MenuRevisionProperty when aimed.
    };
    Press Aim(int player, int key) const;
    // Runs a press once the poll has returned (see Poll), only where it was aimed: not on a page
    // or dialog opened since, nor behind one, nor on a widget an earlier press of the same poll
    // reached, which may show other controls now (a menu turned into its confirmation).
    void Act(const Press& press);
    // Sends a pointer's hover (kind 0, a move at `position`) or its leaving (kind 1) to `target`.
    void SendHover(const QPointer<QWidget>& target, QPointF position, int player, int kind);
    QWidget* KeyTarget(int player) const;
    void ClickAt(int player, QWidget* target, QPointF position);
    void SendKeyTo(int player, QWidget* target, int key);
    // Whether presses are taken now, as Poll() checks: an earlier press of the same poll may have
    // started a game or left the page since.
    bool TakesPresses() const;
    QWidget* TargetAt(QPointF position) const;

    Core::HID::HIDCore& hid_core;
    std::function<bool()> enabled_for;
    std::array<Player, MaxPlayers> players{};
    std::unique_ptr<PadReader> pads;
    QTimer pad_refresh;
    QTimer poll_timer;
    QTimer need_timer;
    QElapsedTimer clock;
    qint64 last_poll = 0;
    u64 polls = 0;
    // The widgets presses of poll `reached_poll` reached (see Act).
    u64 reached_poll = 0;
    QList<QPointer<QWidget>> reached;
    bool active = false;
    bool running = false;  // Reading pads now.
    int key_player = -1;
    bool prime = false;    // First poll after activation only records held buttons.
    bool sending = false;  // Our own synthetic mouse events, which must not move player 1.
    bool polling = false;  // In Poll(): hover events are queued behind its presses (see Poll).
    Pointer::EmulationState state = Pointer::EmulationState::Stopped;
    std::shared_ptr<void> own_sticks; // Keeps OwnSticks up to date while the layer runs.
};

} // namespace Channel
