// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>

#include <QCoreApplication>
#include <QFontMetrics>
#include <QModelIndex>
#include <QPainter>
#include <QPen>

#include "lichii/game/wireless_badge.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/game_list/game_list_p.h"

namespace WirelessBadge {

namespace {

constexpr int Padding = 8;
constexpr int IconSize = 12;
constexpr int IconGap = 5;
constexpr int TextStart = Padding + IconSize + IconGap;

const QFont& BadgeFont() {
    static const QFont font = Spotlight::Font(11, 600);
    return font;
}

} // namespace

bool Shown(const QModelIndex& game) {
    return game.siblingAtColumn(0).data(GameListItemPath::LocalWirelessRole).toBool();
}

QString Label() {
    return QCoreApplication::translate("WirelessBadge", "Local wireless");
}

QString ToolTip() {
    return QCoreApplication::translate("WirelessBadge",
                                       "Supports local wireless multiplayer (LDN)");
}

int Width(int max_width) {
    if (max_width < Height) {
        return 0;
    }
    const QFontMetricsF metrics(BadgeFont());
    const int whole =
        TextStart + static_cast<int>(std::ceil(metrics.horizontalAdvance(Label()))) + Padding;
    return whole <= max_width ? whole : Height;
}

void Paint(QPainter& painter, const QRect& rect) {
    if (rect.isEmpty()) {
        return;
    }
    using namespace Spotlight;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    const QColor fill = Color::WithAlpha(Color::Window(), IsLight() ? 0xef : 0xd9);
    painter.setPen(QPen(Color::Stroke(), 1));
    painter.setBrush(fill);
    const QRectF pill = QRectF(rect).adjusted(0.5, 0.5, -0.5, -0.5);
    const qreal radius = pill.height() / 2.0;
    painter.drawRoundedRect(pill, radius, radius);

    const bool icon_only = rect.width() <= Height;
    const int icon_x = icon_only ? rect.center().x() - IconSize / 2 + 1 : rect.x() + Padding;
    painter.drawPixmap(
        icon_x, rect.center().y() - IconSize / 2 + 1,
        IconPixmap(u"broadcast", IconSize, Color::Info(), painter.device()->devicePixelRatioF()));
    if (!icon_only) {
        painter.setFont(BadgeFont());
        painter.setPen(Color::TextSoft());
        const QRect text = rect.adjusted(TextStart, 0, -Padding, 0);
        painter.drawText(text, Qt::AlignVCenter | Qt::AlignLeft, Label());
    }
    painter.restore();
}

} // namespace WirelessBadge
