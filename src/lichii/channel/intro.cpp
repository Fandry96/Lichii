// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <numbers>

#include <QEasingCurve>
#include <QGuiApplication>
#include <QIcon>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>

#include "lichii/channel/intro.h"

namespace Channel {

namespace {

// The phases, in milliseconds: pop up, shake, fly to the header while the window fades in.
constexpr qreal PopMs = 520;
constexpr qreal ShakeMs = 700;
constexpr qreal FlyMs = 800;
constexpr qreal TotalMs = PopMs + ShakeMs + FlyMs;
constexpr qreal BigLogo = 260; // Pixels on the desktop.

qreal Phase(qreal ms, qreal start, qreal length) {
    return std::clamp((ms - start) / length, 0.0, 1.0);
}

} // namespace

Intro::Intro(QWidget* window_, std::function<QRectF()> target_)
    : QWidget(nullptr, Qt::FramelessWindowHint | Qt::Tool | Qt::WindowStaysOnTopHint |
                           Qt::NoDropShadowWindowHint),
      window(window_), target(std::move(target_)) {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_DeleteOnClose, false);
    setFocusPolicy(Qt::StrongFocus);
    // Over the whole screen the Lichii window is on, so the logo can fly anywhere on it.
    QScreen* screen = window ? window->screen() : QGuiApplication::primaryScreen();
    setGeometry(screen->geometry());
    logo = QIcon(QStringLiteral(":/img/lichii.ico")).pixmap(QSize(256, 256));
    if (window) {
        window->setWindowOpacity(0.0);
    }
    clock.setStartValue(0.0);
    clock.setEndValue(TotalMs);
    clock.setDuration(static_cast<int>(TotalMs));
    connect(&clock, &QVariantAnimation::valueChanged, this, &Intro::Tick);
    connect(&clock, &QVariantAnimation::finished, this, &Intro::End);
    clock.start();
}

Intro::~Intro() {
    // Never leave the window see-through.
    if (window) {
        window->setWindowOpacity(1.0);
    }
}

void Intro::Tick() {
    const qreal ms = clock.currentValue().toReal();
    const qreal fly =
        QEasingCurve(QEasingCurve::InOutCubic).valueForProgress(Phase(ms, PopMs + ShakeMs, FlyMs));
    if (window) {
        window->setWindowOpacity(fly);
    }
    update();
}

void Intro::End() {
    if (done) {
        return;
    }
    done = true;
    clock.stop();
    if (window) {
        window->setWindowOpacity(1.0);
        window->activateWindow();
    }
    hide();
    emit Finished();
}

void Intro::Skip() {
    End();
}

void Intro::keyPressEvent(QKeyEvent* event) {
    Skip();
    event->accept();
}

void Intro::mousePressEvent(QMouseEvent* event) {
    Skip();
    event->accept();
}

void Intro::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.fillRect(rect(), Qt::transparent);
    p.setCompositionMode(QPainter::CompositionMode_SourceOver);
    const qreal ms = clock.currentValue().toReal();

    const qreal pop = QEasingCurve(QEasingCurve::OutBack).valueForProgress(Phase(ms, 0, PopMs));
    const qreal shake = Phase(ms, PopMs, ShakeMs);
    const qreal fly =
        QEasingCurve(QEasingCurve::InOutCubic).valueForProgress(Phase(ms, PopMs + ShakeMs, FlyMs));

    // Starts in the middle of the Lichii window, ends on the header logo.
    const QRectF frame = window ? QRectF(window->frameGeometry()) : QRectF(geometry());
    const QPointF centre = mapFromGlobal(frame.center().toPoint());
    const QRectF end = target ? QRectF(mapFromGlobal(target().topLeft().toPoint()),
                                       target().size())
                              : QRectF(centre, QSizeF(1, 1));
    const qreal big = BigLogo * (0.35 + 0.65 * pop);
    const QRectF start(centre.x() - big / 2, centre.y() - big / 2, big, big);
    const QRectF rect(start.left() + (end.left() - start.left()) * fly,
                      start.top() + (end.top() - start.top()) * fly,
                      start.width() + (end.width() - start.width()) * fly,
                      start.height() + (end.height() - start.height()) * fly);

    // A shake that dies away: a wobble around the middle and a little sideways jolt.
    const bool shaking = shake > 0 && shake < 1;
    const qreal fade_out = 1.0 - shake;
    const qreal angle =
        shaking ? 12.0 * std::sin(shake * 8 * std::numbers::pi) * fade_out : 0.0;
    const qreal jolt = shaking ? 14.0 * std::sin(shake * 10 * std::numbers::pi) * fade_out : 0.0;

    p.setOpacity(std::clamp(Phase(ms, 0, PopMs * 0.4), 0.0, 1.0));
    p.translate(rect.center() + QPointF(jolt, 0));
    p.rotate(angle);
    p.drawPixmap(QRectF(-rect.width() / 2, -rect.height() / 2, rect.width(), rect.height()),
                 logo, logo.rect());
}

} // namespace Channel
