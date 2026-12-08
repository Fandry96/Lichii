// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>

#include "lichii/channel/canvas.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/motion.h"
#include "lichii/channel/own_sticks.h"
#include "lichii/channel/pause_overlay.h"
#include "lichii/channel/pointer_layer.h"
#include "lichii/channel/sounds.h"
#include "lichii/spotlight/theme.h"
#include "lichii/util/controller_navigation.h"

namespace Channel {

PauseOverlay::PauseOverlay(QWidget* anchor_, const QString& game_title,
                           Core::HID::HIDCore& hid_core, InputCommon::InputSubsystem* input)
    : QWidget(anchor_ ? anchor_->window() : nullptr, Qt::Tool | Qt::FramelessWindowHint),
      anchor(anchor_), title(game_title), navigation(new ControllerNavigation(hid_core, this)),
      pointers(new PointerLayer(hid_core, input, this)) {
    setObjectName(QStringLiteral("channelPauseOverlay"));
    // Its pointer layer reads controllers too: one route each (see PointerLayer).
    navigation->SetConnectedOnly(true);
    // Sticks as far as they move for player 1 (see OwnSticks).
    navigation->SetStickReader(OwnSticks::ForNavigation(hid_core));
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_DeleteOnClose);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    pointers->SetEnabledFor([] { return true; });
    pointers->SetEmulationState(Pointer::EmulationState::Paused);
    // Queued: the controller reports presses while holding its own lock, and acting on one
    // (reconnecting players, opening settings, starting a game) takes that lock again.
    // A key from a controller another player owns acts for that player, through the pointers.
    // The menu's revision is read as the press is reported: one queued behind a press that turned
    // the menu into its confirmation (or back) was meant for what it showed before.
    const auto from = &ControllerNavigation::TriggerKeyboardEventFrom;
    connect(
        navigation, from, this,
        [this](Qt::Key key, int input, int records) {
            const int revision = menu_revision.load();
            // Wide: the captures then need no padding.
            const qint64 tile = pointer_tile.load();
            const qint64 focus = focus_tile.load();
            QMetaObject::invokeMethod(
                this,
                [this, key, input, records, revision, tile, focus] {
                    if (revision != menu_revision.load() ||
                        !PointerLayer::NavigationKeyOwned(input, records)) {
                        return;
                    }
                    // Nor does an Enter reported while player 1 pointed at one tile press
                    // another the pointer reached since.
                    if ((key == Qt::Key_Return || key == Qt::Key_Enter) &&
                        tile != pointer_tile.load()) {
                        return;
                    }
                    // The pointer may have moved before its hover reached here: the tile it is
                    // on now, which its click would press, must be that one too.
                    // Without the pointer it presses the focus: the one it had when reported.
                    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
                        const auto at = pointers->ShownAt(0);
                        if (at ? TileAt(Canvas::Map(this, QPointF(mapFromGlobal(*at)))) != tile
                               : focus != selected) {
                            return;
                        }
                    }
                    // Controllers still report while another program is in front: only act when
                    // Lichii is.
                    if (isVisible() &&
                        QGuiApplication::applicationState() == Qt::ApplicationActive) {
                        QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
                        keyPressEvent(&press);
                    }
                },
                Qt::QueuedConnection);
        },
        Qt::DirectConnection);
    if (QWidget* top = parentWidget()) {
        top->installEventFilter(this);
    }
    intro.setStartValue(0.0);
    intro.setEndValue(1.0);
    intro.setDuration(Motion::Ms(180));
    intro.setEasingCurve(QEasingCurve::OutCubic);
    connect(&intro, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
    Reposition();
    show();
    raise();
    activateWindow();
    setFocus(Qt::OtherFocusReason);
    Announce();
    intro.start();
}

PauseOverlay::~PauseOverlay() {
    navigation->UnloadController();
    // Not a child of this overlay (ControllerNavigation keeps no parent).
    delete navigation;
}

void PauseOverlay::SetConfirming(bool on) {
    if (confirming == on) {
        return;
    }
    confirming = on;
    // The tiles moved under a pointer that may stay still (it sends no new hover): the tile it is
    // on in the new layout, none while it doesn't show.
    if (const auto at = pointers->ShownAt(0)) {
        pointer_tile = TileAt(Canvas::Map(this, QPointF(mapFromGlobal(*at))));
    } else {
        pointer_tile = -1;
    }
    ++menu_revision;
    setProperty(PointerLayer::MenuRevisionProperty,
                property(PointerLayer::MenuRevisionProperty).toInt() + 1);
}

void PauseOverlay::Reposition() {
    QWidget* target = anchor && anchor->isVisible() ? anchor.data() : parentWidget();
    if (!target) {
        return;
    }
    const QRect area(target->mapToGlobal(QPoint(0, 0)), target->size());
    setGeometry(area);
    pointers->setGeometry(rect());
}

bool PauseOverlay::eventFilter(QObject* watched, QEvent* event) {
    if (watched == parentWidget() &&
        (event->type() == QEvent::Move || event->type() == QEvent::Resize ||
         event->type() == QEvent::WindowStateChange)) {
        Reposition();
    }
    return QWidget::eventFilter(watched, event);
}

QList<PauseOverlay::Tile> PauseOverlay::Tiles() const {
    if (confirming) {
        return {Tile::ConfirmYes, Tile::ConfirmNo};
    }
    return {Tile::Resume, Tile::Home, Tile::Close, Tile::Settings, Tile::GameSettings,
            Tile::ConsoleHome};
}

QRectF PauseOverlay::TileRect(int index) const {
    const auto count = static_cast<int>(Tiles().size());
    const int columns = confirming ? 2 : 3;
    const int rows = (count + columns - 1) / columns;
    const qreal w = std::clamp(Canvas::Width(this) * 0.22, 170.0, 360.0);
    const qreal h = std::clamp(Canvas::Height(this) * 0.17, 90.0, 170.0);
    const qreal gap = std::max(16.0, Canvas::Width(this) * 0.015);
    const qreal total_w = w * columns + gap * (columns - 1);
    const qreal total_h = h * rows + gap * (rows - 1);
    const qreal left = (Canvas::Width(this) - total_w) / 2;
    const qreal top = std::max(140.0, (Canvas::Height(this) - total_h) / 2 + 30);
    return QRectF(left + (index % columns) * (w + gap), top + (index / columns) * (h + gap), w, h);
}

int PauseOverlay::TileAt(QPoint position) const {
    for (int i = 0; i < Tiles().size(); ++i) {
        if (TileRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

QString PauseOverlay::Label(Tile tile) const {
    switch (tile) {
    case Tile::Resume:
        return tr("Resume");
    case Tile::Close:
        return tr("Close game");
    case Tile::Settings:
        return tr("Settings");
    case Tile::GameSettings:
        return tr("Game settings");
    case Tile::Home:
        return tr("Home");
    case Tile::ConsoleHome:
        return tr("Console HOME");
    case Tile::ConfirmYes:
        return tr("Close game");
    case Tile::ConfirmNo:
        return tr("Keep playing");
    }
    return {};
}

QString PauseOverlay::Detail(Tile tile) const {
    switch (tile) {
    case Tile::Home:
        return tr("Keeps the game suspended");
    case Tile::ConsoleHome:
        return tr("Sends HOME to the game");
    case Tile::Close:
    case Tile::ConfirmYes:
        return tr("Unsaved progress is lost");
    default:
        return {};
    }
}

void PauseOverlay::Announce() {
    focus_tile = selected;
    const auto tiles = Tiles();
    if (selected < 0 || selected >= tiles.size()) {
        return;
    }
    const QString heading = confirming ? tr("Close %1?").arg(title) : tr("Game paused");
    setAccessibleName(tr("%1: %2, button %3 of %4")
                          .arg(heading, Label(tiles[selected]))
                          .arg(selected + 1)
                          .arg(tiles.size()));
    setAccessibleDescription(Detail(tiles[selected]));
}

void PauseOverlay::Press(int index) {
    const auto tiles = Tiles();
    if (index < 0 || index >= tiles.size()) {
        return;
    }
    Sounds::Click();
    switch (tiles[index]) {
    case Tile::Resume:
        emit ResumeRequested();
        break;
    case Tile::Close:
        SetConfirming(true);
        selected = 1; // Default to keeping the game.
        Announce();
        update();
        break;
    case Tile::Settings:
        emit SettingsRequested();
        break;
    case Tile::GameSettings:
        emit GameSettingsRequested();
        break;
    case Tile::Home:
        emit HomeRequested();
        break;
    case Tile::ConsoleHome:
        emit ConsoleHomeRequested();
        break;
    case Tile::ConfirmYes:
        emit CloseRequested();
        break;
    case Tile::ConfirmNo:
        SetConfirming(false);
        selected = 2;
        Announce();
        update();
        break;
    }
}

void PauseOverlay::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) {
        event->accept(); // Taken here, so it never reaches what is behind and moves the focus.
        return;
    }
    focus_player = -1;
    const int count = static_cast<int>(Tiles().size());
    const int columns = confirming ? 2 : 3;
    const int before = selected;
    switch (event->key()) {
    case Qt::Key_Left:
        selected = std::max(0, selected - 1);
        break;
    case Qt::Key_Right:
        selected = std::min(count - 1, selected + 1);
        break;
    case Qt::Key_Up:
        selected = selected >= columns ? selected - columns : selected;
        break;
    case Qt::Key_Down:
        selected = selected + columns < count ? selected + columns : selected;
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        // A held key's repeat presses nothing: one press, one action (held on Close game, it
        // would flip between the menu and the confirmation).
        if (event->isAutoRepeat()) {
            return;
        }
        // Player 1's A (sent by the controller navigation, not typed, nor sent by the pointer
        // layer for another player's pad) presses what player 1's pointer is on while it shows;
        // another player's keys may have moved `selected`.
        if (!event->spontaneous() && pointers != nullptr && pointers->KeyPlayer() < 0 &&
            pointers->IsShown(0)) {
            pointers->Click(0);
            return;
        }
        Press(selected);
        return;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (event->isAutoRepeat()) {
            break;
        }
        if (confirming) {
            SetConfirming(false);
            selected = 2;
        } else {
            emit ResumeRequested();
            return;
        }
        break;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    if (selected != before) {
        Sounds::Hover();
    }
    Announce();
    update();
    event->accept();
}

void PauseOverlay::mouseMoveEvent(QMouseEvent* event) {
    const int player = event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    const int tile = TileAt(Canvas::Map(this, event->position()));
    if (player == 0) {
        pointer_tile = tile;
    }
    // Player 1's A presses the focus, so other players' pointers don't move it; they press
    // what they point at with their own A.
    if (player == 0 && tile >= 0 && tile != selected) {
        focus_player = player;
        selected = tile;
        Sounds::Hover();
        Announce();
        update();
    }
    setCursor(tile >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
}

void PauseOverlay::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        Press(TileAt(Canvas::Map(this, event->position())));
    } else if (event->button() == Qt::RightButton) {
        emit ResumeRequested();
    }
}

void PauseOverlay::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal t = intro.state() == QAbstractAnimation::Running ? intro.currentValue().toReal() : 1.0;
    // Dim the paused frame behind.
    p.fillRect(Canvas::Rect(this), QColor(6, 8, 14, static_cast<int>(185 * t)));
    p.setOpacity(t);

    p.setPen(QColor(0xf2, 0xf4, 0xf8));
    p.setFont(Theme::Font(30, 750));
    const qreal heading = TileRect(0).top() - 110;
    p.drawText(QRectF(0, heading, Canvas::Width(this), 44), Qt::AlignCenter,
               confirming ? tr("Close %1?").arg(title) : tr("Game paused"));
    p.setPen(QColor(0xa8, 0xae, 0xbc));
    p.setFont(Theme::Font(16, 600));
    p.drawText(QRectF(0, heading + 46, Canvas::Width(this), 26), Qt::AlignCenter,
               confirming ? tr("Unsaved progress will be lost.") : title);

    const auto tiles = Tiles();
    const QColor focus_color =
        focus_player >= 0 ? Theme::PlayerColor(focus_player) : Theme::Focus();
    for (int i = 0; i < tiles.size(); ++i) {
        QRectF r = TileRect(i);
        const bool focus = i == selected;
        if (focus) {
            r.adjust(-5, -5, 5, 5);
        }
        const bool primary = tiles[i] == Tile::Resume ||
                             (confirming && tiles[i] == Tile::ConfirmNo);
        const bool danger = tiles[i] == Tile::ConfirmYes;
        QColor fill(0x24, 0x28, 0x33, 240);
        if (primary) {
            fill = Theme::Highlight();
        } else if (danger) {
            fill = QColor(0xd9, 0x3d, 0x4a);
        }
        Theme::PaintGlass(p, r, 22, fill, focus ? focus_color : QColor(255, 255, 255, 50),
                          focus ? 4.0 : 1.5);
        p.setPen(Qt::white);
        p.setFont(Theme::Font(20, 750));
        const QString detail = Detail(tiles[i]);
        const QRectF label_rect = detail.isEmpty() ? r : r.adjusted(0, 0, 0, -r.height() * 0.22);
        p.drawText(label_rect, Qt::AlignCenter, Label(tiles[i]));
        if (!detail.isEmpty()) {
            p.setPen(QColor(255, 255, 255, 170));
            p.setFont(Theme::Font(13, 550));
            p.drawText(r.adjusted(8, r.height() * 0.5, -8, -8), Qt::AlignHCenter | Qt::AlignTop,
                       detail);
        }
    }
    p.setOpacity(1.0);
    p.setPen(QColor(0xa8, 0xae, 0xbc));
    p.setFont(Theme::Font(13, 550));
    p.drawText(QRectF(0, Canvas::Height(this) - 40, Canvas::Width(this), 24), Qt::AlignCenter,
               tr("Logo button or B to resume"));
}

} // namespace Channel
