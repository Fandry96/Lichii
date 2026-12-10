// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QRect>
#include <QString>

class QModelIndex;
class QPainter;

/// A compact pill indicating that a game's control.nacp declares local wireless (LDN) play.
namespace WirelessBadge {

inline constexpr int Height = 22;

/// True when the game declares a local wireless communication ID.
bool Shown(const QModelIndex& game);

QString Label();

QString ToolTip();

/// Width for at most max_width: icon + label when it fits, icon-only Height when room is tight,
/// or 0 when even the icon does not fit.
int Width(int max_width);

void Paint(QPainter& painter, const QRect& rect);

} // namespace WirelessBadge
