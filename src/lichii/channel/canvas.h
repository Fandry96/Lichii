// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include <QPainter>
#include <QPointF>
#include <QRectF>
#include <QWidget>

// The Channel pages lay themselves out on a canvas sized for a 1920 x 1080 window and are drawn
// scaled to the real window, so every page keeps its proportions at any window size. Layout and
// hit testing use canvas units; the painter and mouse positions are converted at the edges.
namespace Channel::Canvas {

inline constexpr qreal BaseWidth = 1920.0;
inline constexpr qreal BaseHeight = 1080.0;

// Real pixels per canvas unit.
inline qreal Scale(const QWidget* widget) {
    const qreal fit = std::min(widget->width() / BaseWidth, widget->height() / BaseHeight);
    return std::clamp(fit, 0.35, 3.0);
}

// The widget's size in canvas units: at least 1920 x 1080 in one direction, more in the other
// when the window's shape differs.
inline qreal Width(const QWidget* widget) {
    return widget->width() / Scale(widget);
}

inline qreal Height(const QWidget* widget) {
    return widget->height() / Scale(widget);
}

inline int IWidth(const QWidget* widget) {
    return static_cast<int>(Width(widget));
}

inline int IHeight(const QWidget* widget) {
    return static_cast<int>(Height(widget));
}

inline QRectF Rect(const QWidget* widget) {
    return QRectF(0, 0, Width(widget), Height(widget));
}

// Starts painting in canvas units.
inline void Begin(QPainter& painter, const QWidget* widget) {
    const qreal scale = Scale(widget);
    painter.scale(scale, scale);
}

// A position from a mouse event, in canvas units.
inline QPoint Map(const QWidget* widget, QPointF position) {
    return (position / Scale(widget)).toPoint();
}

// A rectangle in canvas units, in real pixels (for child widgets placed over a page).
inline QRect ToReal(const QWidget* widget, const QRectF& rect) {
    const qreal scale = Scale(widget);
    return QRectF(rect.topLeft() * scale, rect.size() * scale).toAlignedRect();
}

} // namespace Channel::Canvas
