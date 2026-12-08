// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QGraphicsOpacityEffect>
#include <QPointer>
#include <QPropertyAnimation>
#include <QWidget>

#include "qt_common/config/uisettings.h"

// Channel page transitions, all following Settings > Animations.
namespace Channel::Motion {

inline bool Enabled() {
    return UISettings::values.channel_animations.GetValue();
}

// A duration, or 0 (the end state at once) with animations off.
inline int Ms(int ms) {
    return Enabled() ? ms : 0;
}

namespace Detail {
inline void Fade(QWidget* widget, qreal from, qreal to, int ms, bool delete_after) {
    auto* effect = new QGraphicsOpacityEffect(widget);
    effect->setOpacity(from);
    widget->setGraphicsEffect(effect);
    auto* animation = new QPropertyAnimation(effect, "opacity", widget);
    animation->setDuration(ms);
    animation->setStartValue(from);
    animation->setEndValue(to);
    animation->setEasingCurve(to > from ? QEasingCurve::OutCubic : QEasingCurve::InCubic);
    if (delete_after) {
        QObject::connect(
            animation, &QAbstractAnimation::finished, widget, [widget] { widget->deleteLater(); },
            Qt::QueuedConnection);
    } else {
        // Removes only this effect. A fade-out may have replaced it before this runs, with a new
        // effect at the same address; that one stays, or the fade-out would stop short and leave
        // its page on screen.
        QObject::connect(
            animation, &QAbstractAnimation::finished, widget,
            [widget, guard = QPointer<QGraphicsOpacityEffect>(effect)] {
                if (guard && widget->graphicsEffect() == guard.data()) {
                    widget->setGraphicsEffect(nullptr);
                }
            },
            Qt::QueuedConnection);
    }
    animation->start(QAbstractAnimation::DeleteWhenStopped);
}
} // namespace Detail

// Fades a page in as it opens.
inline void FadeIn(QWidget* widget, int ms = 200) {
    if (Enabled() && widget->graphicsEffect() == nullptr) {
        Detail::Fade(widget, 0.0, 1.0, ms, false);
    }
}

// Fades a page out, then deletes it. It takes no more input meanwhile.
inline void FadeOutAndDelete(QWidget* widget, int ms = 160) {
    if (widget == nullptr) {
        return;
    }
    // Closing: no more clicks or keys, whether it fades or goes at once.
    widget->setAttribute(Qt::WA_TransparentForMouseEvents);
    widget->setFocusPolicy(Qt::NoFocus);
    widget->clearFocus();
    if (!Enabled() || !widget->isVisible()) {
        widget->deleteLater();
        return;
    }
    widget->setGraphicsEffect(nullptr);
    Detail::Fade(widget, 1.0, 0.0, ms, true);
}

} // namespace Channel::Motion
