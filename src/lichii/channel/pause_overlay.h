// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include <QList>
#include <QPointer>
#include <QVariantAnimation>
#include <QWidget>

class ControllerNavigation;

namespace Core::HID {
class HIDCore;
}

namespace InputCommon {
class InputSubsystem;
}

namespace Channel {

class PointerLayer;

// The "Game paused" overlay the controller's logo button opens over a running game. It floats
// above the game's frame (a tool window, since the frame is a native surface), dims it, and
// offers big tiles for the pointer and the d-pad.
class PauseOverlay final : public QWidget {
    Q_OBJECT

public:
    PauseOverlay(QWidget* anchor, const QString& game_title, Core::HID::HIDCore& hid_core,
                 InputCommon::InputSubsystem* input);
    ~PauseOverlay() override;

    // Follows the game frame when the window moves or resizes.
    void Reposition();

signals:
    void ResumeRequested();
    void CloseRequested();
    void SettingsRequested();
    void GameSettingsRequested();
    void HomeRequested();
    void ConsoleHomeRequested();

protected:
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    enum class Tile { Resume, Close, Settings, GameSettings, Home, ConsoleHome, ConfirmYes, ConfirmNo };
    QList<Tile> Tiles() const;
    QRectF TileRect(int index) const;
    int TileAt(QPoint position) const;
    void Press(int index);
    QString Label(Tile tile) const;
    QString Detail(Tile tile) const;
    /// Names the focused button for screen readers.
    void Announce();
    /// Turns the menu into its close confirmation or back, as a change pointer presses aimed
    /// before it don't reach (see PointerLayer::MenuRevisionProperty).
    void SetConfirming(bool on);

    QPointer<QWidget> anchor;
    QString title;
    ControllerNavigation* navigation;
    PointerLayer* pointers;
    // Counts the turns into the confirmation and back, as read when a controller reports a press
    // (on its own thread): a press reported before one isn't acted on after it.
    std::atomic<int> menu_revision{0};
    // The tile player 1's pointer (or the mouse) was last moved onto, -1 for none; read with the
    // revision, as player 1's A presses what it points at (or the focus it moved).
    std::atomic<int> pointer_tile{-1};
    // `selected` as last announced (Announce() follows every change of it): a press on the focus
    // reported before the focus moved isn't acted on after.
    std::atomic<int> focus_tile{0};
    int selected = 0;
    int focus_player = -1;
    bool confirming = false;
    QVariantAnimation intro;
};

} // namespace Channel
