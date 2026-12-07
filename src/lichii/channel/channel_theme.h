// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>

#include <QColor>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>

#include <string>

#include <QDate>
#include <QFont>
#include <QPixmap>
#include <QPixmapCache>

#include "lichii/channel/channel_art.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/config/uisettings.h"

// Colours and drawing helpers shared by the Channel pages. All art is drawn here with QPainter.
namespace Channel::Theme {

// One colour per player, used for the pointer and that player's controller card.
inline QColor PlayerColor(int player) {
    static constexpr std::array<QRgb, 8> colors{
        0xff3b3b, // P1 red
        0x3d8bff, // P2 blue
        0x35c96b, // P3 green
        0xffd23f, // P4 yellow
        0xff8a2b, // P5 orange
        0xa66bff, // P6 purple
        0x2fd6e6, // P7 cyan
        0xff6bc1, // P8 pink
    };
    return QColor::fromRgb(colors[static_cast<std::size_t>(player) % colors.size()]);
}

inline bool Light() { return Spotlight::IsLight(); }

// A colour picked in Settings (#rrggbb), or nullptr for the theme's own. Parsed once per change.
template <int Slot>
inline const QColor* Picked(const std::string& value) {
    static std::string last = "\x01";
    static QColor color;
    if (value != last) {
        last = value;
        color = value.empty() ? QColor{} : QColor(QString::fromStdString(value));
    }
    return color.isValid() ? &color : nullptr;
}
inline const QColor* MenuColor() {
    return Picked<0>(UISettings::values.channel_menu_color.GetValue());
}
inline const QColor* ButtonColor() {
    return Picked<1>(UISettings::values.channel_button_color.GetValue());
}
inline const QColor* HighlightColor() {
    return Picked<2>(UISettings::values.channel_highlight_color.GetValue());
}

// The theme's own colours, before any picked in Settings.
inline QColor DefaultBackdrop() {
    return Light() ? QColor(0xf7, 0xf9, 0xfc) : QColor(0x14, 0x17, 0x1f);
}
inline QColor DefaultGlass() {
    return Light() ? QColor(255, 255, 255, 248) : QColor(0x24, 0x28, 0x33, 235);
}
inline QColor DefaultFocus() { return PlayerColor(0); }

// Text reads dark on a pale button colour and light on a dark one.
inline bool DarkInk() {
    if (const QColor* button = ButtonColor()) {
        return button->lightnessF() > 0.6;
    }
    return Light();
}

inline QColor Backdrop() {
    if (const QColor* menu = MenuColor()) {
        return *menu;
    }
    return DefaultBackdrop();
}
inline QColor BackdropLow() {
    if (const QColor* menu = MenuColor()) {
        return menu->darker(125);
    }
    return Light() ? QColor(0xe1, 0xe7, 0xef) : QColor(0x0c, 0x0e, 0x14);
}
inline QColor Ink() { return DarkInk() ? QColor(0x2a, 0x2f, 0x3a) : QColor(0xf2, 0xf4, 0xf8); }
inline QColor InkSoft() { return DarkInk() ? QColor(0x5d, 0x64, 0x72) : QColor(0xa8, 0xae, 0xbc); }
inline QColor Glass() {
    if (const QColor* button = ButtonColor()) {
        QColor fill = *button;
        fill.setAlpha(Light() ? 248 : 235);
        return fill;
    }
    return DefaultGlass();
}
inline QColor GlassEdge() { return Light() ? QColor(0xcc, 0xd4, 0xdf) : QColor(255, 255, 255, 46); }
inline QColor Placeholder() { return Light() ? QColor(255, 255, 255, 165) : QColor(255, 255, 255, 14); }
inline QColor Highlight() { return QColor(0x4a, 0xb8, 0xff); }
// What the d-pad, stick or keyboard has selected: the highlight colour picked in Settings, else
// red, player 1's colour.
inline QColor Focus() {
    if (const QColor* highlight = HighlightColor()) {
        return *highlight;
    }
    return DefaultFocus();
}

// Milliseconds per frame for Channel animations (Settings > Menu frame rate).
inline int FrameMs() {
    return 1000 / std::clamp(UISettings::values.channel_fps.GetValue(), 20, 144);
}

// Applies the picture memory setting to the shared cache of scaled pictures.
inline void ApplyCacheLimit() {
    QPixmapCache::setCacheLimit(
        std::clamp(UISettings::values.channel_cache_mb.GetValue(), 16, 1024) * 1024);
}

// True on the player's birthday (Settings > Birthday).
inline bool Birthday() {
    // Asked on every frame while the home animates: remember the answer for the setting and day.
    static std::string cached_setting;
    static QDate cached_today;
    static bool cached = false;
    const std::string& setting = UISettings::values.channel_birthday.GetValue();
    const QDate now = QDate::currentDate();
    if (setting == cached_setting && now == cached_today) {
        return cached;
    }
    cached_setting = setting;
    cached_today = now;
    cached = [&setting, &now] {
        const QDate day = QDate::fromString(
            QStringLiteral("2000-") + QString::fromStdString(setting), QStringLiteral("yyyy-MM-dd"));
        if (!day.isValid()) {
            return false;
        }
        if (day.month() == 2 && day.day() == 29 && !QDate::isLeapYear(now.year())) {
            return now.month() == 2 && now.day() == 28;
        }
        return now.month() == day.month() && now.day() == day.day();
    }();
    return cached;
}

// Draws `image` filling `rect` (cropped to its shape), from a copy scaled once to the size it
// shows at and kept in the picture cache, so big art isn't scaled again every frame.
inline void PaintCached(QPainter& painter, const QRectF& rect, const QImage& image) {
    if (image.isNull() || rect.isEmpty()) {
        return;
    }
    const QTransform world = painter.worldTransform();
    const qreal zoom = std::sqrt(std::abs(world.determinant()));
    const qreal dpr = painter.device() != nullptr ? painter.device()->devicePixelRatioF() : 1.0;
    const QSize pixels = (rect.size() * zoom * dpr).toSize().expandedTo(QSize(1, 1));
    const QString key = QStringLiteral("chcover:%1:%2x%3")
                            .arg(image.cacheKey())
                            .arg(pixels.width())
                            .arg(pixels.height());
    QPixmap scaled;
    if (!QPixmapCache::find(key, &scaled)) {
        // The middle part in the target's shape, then scaled to its size.
        const qreal ratio = static_cast<qreal>(pixels.width()) / pixels.height();
        QRect middle = image.rect();
        if (image.width() > image.height() * ratio) {
            const int width = std::max(1, qRound(image.height() * ratio));
            middle = QRect((image.width() - width) / 2, 0, width, image.height());
        } else {
            const int height = std::max(1, qRound(image.width() / ratio));
            middle = QRect(0, (image.height() - height) / 2, image.width(), height);
        }
        scaled = QPixmap::fromImage(image.copy(middle).scaled(pixels, Qt::IgnoreAspectRatio,
                                                              Qt::SmoothTransformation));
        QPixmapCache::insert(key, scaled);
    }
    painter.drawPixmap(rect, scaled, QRectF(scaled.rect()));
}

// The Channel pages' text font: the one uploaded in Settings, else Lichii's own.
inline QFont Font(int pixel_size, int weight = 500) {
    const QString family = Art::FontFamily();
    if (family.isEmpty()) {
        return Spotlight::Font(pixel_size, weight);
    }
    QFont font(family);
    font.setPixelSize(pixel_size);
    font.setWeight(QFont::Weight(weight));
    font.setHintingPreference(QFont::PreferNoHinting);
    return font;
}

inline QFont DisplayFont(int pixel_size) {
    const QString family = Art::FontFamily();
    if (family.isEmpty()) {
        return Spotlight::DisplayFont(pixel_size);
    }
    QFont font(family);
    font.setPixelSize(pixel_size);
    font.setWeight(QFont::Bold);
    font.setHintingPreference(QFont::PreferNoHinting);
    return font;
}

// The soft backdrop behind every Channel page: a vertical wash with faint horizontal lines.
inline void PaintBackdrop(QPainter& painter, const QRectF& area) {
    QLinearGradient wash(area.topLeft(), area.bottomLeft());
    wash.setColorAt(0.0, Backdrop());
    wash.setColorAt(1.0, BackdropLow());
    painter.fillRect(area, wash);
    painter.save();
    // Light mode: faint blue lines on white, like a TV menu; dark mode: faint white lines.
    QColor line = Light() ? QColor(0x4a, 0x8a, 0xd0, 13) : QColor(255, 255, 255, 6);
    painter.setPen(QPen(line, 1));
    for (qreal y = area.top() + 3; y < area.bottom(); y += 6) {
        painter.drawLine(QPointF(area.left(), y), QPointF(area.right(), y));
    }
    painter.restore();
}

// A rounded glass panel with a light top edge, the shape of every tile and button.
inline void PaintGlass(QPainter& painter, const QRectF& rect, qreal radius, const QColor& fill,
                       const QColor& edge, qreal edge_width = 1.5) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    path.addRoundedRect(rect, radius, radius);
    if (Light() && fill.alpha() > 200) {
        // On the pale backdrop a soft shadow lifts the panel off the page.
        for (const auto& [offset, grow, alpha] : {std::tuple{5.0, 2.0, 10}, std::tuple{2.0, 0.5, 16}}) {
            QPainterPath shadow;
            shadow.addRoundedRect(rect.adjusted(-grow, -grow + offset, grow, grow + offset),
                                  radius + grow, radius + grow);
            painter.fillPath(shadow, QColor(0x1a, 0x2a, 0x40, alpha));
        }
    }
    painter.fillPath(path, fill);
    QLinearGradient shine(rect.topLeft(), rect.bottomLeft());
    shine.setColorAt(0.0, QColor(255, 255, 255, Light() ? 90 : 34));
    shine.setColorAt(0.45, QColor(255, 255, 255, 0));
    painter.fillPath(path, shine);
    painter.setPen(QPen(edge, edge_width));
    painter.setBrush(Qt::NoBrush);
    painter.drawPath(path);
    painter.restore();
}

} // namespace Channel::Theme
