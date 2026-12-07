// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QApplication>
#include <QKeyEvent>
#include <QPointer>
#include <QWidget>

namespace Channel {

// The settings window (or other modal dialog) opened over `window`, or nullptr. A dialog opened
// from such a dialog (a mapping dialog from the Controls page) counts too.
inline QWidget* ModalOver(const QWidget* window) {
    QWidget* modal = QApplication::activeModalWidget();
    if (modal == nullptr) {
        return nullptr;
    }
    for (const QWidget* owner = modal->parentWidget(); owner != nullptr;
         owner = owner->parentWidget()) {
        if (owner->window() == window) {
            return modal;
        }
        owner = owner->window();
    }
    return nullptr;
}

// Sends a key press and, if the receiver is still there, its release.
inline void SendKeyPress(QWidget* target, Qt::Key key, Qt::KeyboardModifiers modifiers,
                         const QString& text) {
    // The press may close the receiver (Escape, or a button that closes the dialog).
    const QPointer<QWidget> receiver = target;
    QKeyEvent press(QEvent::KeyPress, key, modifiers, text);
    QCoreApplication::sendEvent(receiver, &press);
    if (receiver) {
        QKeyEvent release(QEvent::KeyRelease, key, modifiers, text);
        QCoreApplication::sendEvent(receiver, &release);
    }
}

// Moves through a dialog opened from the Channel home with controller keys: up and down step
// between options (and scroll the page with them), A presses the option, B closes the dialog.
// Returns false when there is no such dialog, or a button is being mapped and listens itself.
inline bool SendKeyToDialog(const QWidget* window, Qt::Key key) {
    QWidget* modal = ModalOver(window);
    if (modal == nullptr || QWidget::keyboardGrabber() != nullptr) {
        return false;
    }
    // A popup open in the dialog (a combo box's list, a menu) takes the keys as they are: up and
    // down move its highlight, A picks the item and B closes it.
    if (QWidget* popup = QApplication::activePopupWidget()) {
        QWidget* target = popup->focusWidget() != nullptr ? popup->focusWidget() : popup;
        SendKeyPress(target, key, Qt::NoModifier, {});
        return true;
    }
    QWidget* focus = QApplication::focusWidget();
    if (focus == nullptr || focus->window() != modal) {
        focus = modal;
    }
    Qt::Key sent = key;
    switch (key) {
    case Qt::Key_Up:
        sent = Qt::Key_Backtab;
        break;
    case Qt::Key_Down:
        sent = Qt::Key_Tab;
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        sent = Qt::Key_Space;
        break;
    default:
        break;
    }
    const Qt::KeyboardModifiers modifiers =
        sent == Qt::Key_Backtab ? Qt::ShiftModifier : Qt::NoModifier;
    const QString text = sent == Qt::Key_Space ? QStringLiteral(" ") : QString{};
    SendKeyPress(focus, sent, modifiers, text);
    return true;
}

} // namespace Channel
