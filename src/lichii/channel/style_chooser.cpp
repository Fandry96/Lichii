// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <utility>

#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include "lichii/channel/canvas.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/own_sticks.h"
#include "lichii/channel/pointer_layer.h"
#include "lichii/channel/style_chooser.h"
#include "lichii/spotlight/theme.h"
#include "lichii/util/controller_navigation.h"

namespace Channel {

namespace {

QString StyleName(Settings::LauncherStyle style) {
    switch (style) {
    case Settings::LauncherStyle::Spotlight:
        return StyleChooser::tr("Lichii");
    case Settings::LauncherStyle::Classic:
        return StyleChooser::tr("Basic");
    case Settings::LauncherStyle::Channel:
        return StyleChooser::tr("Channel");
    }
    return {};
}

QString StyleDetail(Settings::LauncherStyle style) {
    switch (style) {
    case Settings::LauncherStyle::Spotlight:
        return StyleChooser::tr("The newest grid, with large game art.");
    case Settings::LauncherStyle::Classic:
        return StyleChooser::tr("The simple list or grid with the menu bar.");
    case Settings::LauncherStyle::Channel:
        return StyleChooser::tr("A TV-style tile menu with pointers for every player.");
    }
    return {};
}

void PaintSpotlightPreview(QPainter& p, const QRectF& r) {
    p.fillRect(r, QColor(0x0b, 0x0c, 0x10));
    const qreal u = r.width() / 40.0;
    // Hero art band with a warm gradient and a title block.
    QRectF hero(r.left(), r.top() + 3 * u, r.width(), r.height() * 0.52);
    QLinearGradient art(hero.topLeft(), hero.bottomRight());
    art.setColorAt(0.0, QColor(0x5a, 0x2a, 0x6e));
    art.setColorAt(1.0, QColor(0xff, 0x6b, 0x95));
    p.fillRect(hero, art);
    QLinearGradient fade(hero.topLeft(), hero.bottomLeft());
    fade.setColorAt(0.4, QColor(11, 12, 16, 0));
    fade.setColorAt(1.0, QColor(11, 12, 16, 255));
    p.fillRect(hero, fade);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(255, 255, 255, 220));
    p.drawRoundedRect(QRectF(hero.left() + 2 * u, hero.bottom() - 7 * u, 12 * u, 1.6 * u), u, u);
    p.setBrush(QColor(0xff, 0x6b, 0x95));
    p.drawRoundedRect(QRectF(hero.left() + 2 * u, hero.bottom() - 4 * u, 6 * u, 2.2 * u), u, u);
    // Top bar.
    p.setBrush(QColor(255, 255, 255, 30));
    p.drawRoundedRect(QRectF(r.left() + 13 * u, r.top() + 0.8 * u, 14 * u, 1.6 * u), u, u);
    // A row of covers.
    const qreal cover = (r.width() - 4 * u - 5 * u) / 6.0;
    for (int i = 0; i < 6; ++i) {
        QRectF c(r.left() + 2 * u + i * (cover + u), hero.bottom() + 1.5 * u, cover, cover * 1.3);
        p.setBrush(QColor::fromHsv((i * 47 + 200) % 360, 120, 150));
        p.drawRoundedRect(c, u * 0.8, u * 0.8);
    }
}

void PaintBasicPreview(QPainter& p, const QRectF& r) {
    p.fillRect(r, QColor(0x1e, 0x1f, 0x24));
    const qreal u = r.width() / 40.0;
    // Menu bar.
    p.fillRect(QRectF(r.left(), r.top(), r.width(), 2.6 * u), QColor(0x2c, 0x2d, 0x33));
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(255, 255, 255, 120));
    for (int i = 0; i < 5; ++i) {
        p.drawRoundedRect(QRectF(r.left() + (1.2 + i * 4.4) * u, r.top() + 0.9 * u, 3.2 * u, 0.8 * u),
                          0.4 * u, 0.4 * u);
    }
    // Column header and list rows with icons.
    qreal y = r.top() + 3.8 * u;
    p.fillRect(QRectF(r.left(), y, r.width(), 1.8 * u), QColor(0x26, 0x27, 0x2d));
    y += 2.4 * u;
    const qreal row = (r.bottom() - y - u) / 7.0;
    for (int i = 0; i < 7; ++i) {
        if (i % 2 == 0) {
            p.fillRect(QRectF(r.left(), y, r.width(), row), QColor(255, 255, 255, 8));
        }
        p.setBrush(QColor::fromHsv((i * 53 + 20) % 360, 110, 170));
        p.drawRoundedRect(QRectF(r.left() + u, y + row * 0.15, row * 0.7, row * 0.7), 0.3 * u, 0.3 * u);
        p.setBrush(QColor(255, 255, 255, 150));
        p.drawRoundedRect(QRectF(r.left() + u + row, y + row * 0.35, (10 + (i * 7) % 9) * u, row * 0.3),
                          0.3 * u, 0.3 * u);
        p.setBrush(QColor(255, 255, 255, 60));
        p.drawRoundedRect(QRectF(r.left() + 26 * u, y + row * 0.35, 5 * u, row * 0.3), 0.3 * u,
                          0.3 * u);
        p.drawRoundedRect(QRectF(r.left() + 33 * u, y + row * 0.35, 5 * u, row * 0.3), 0.3 * u,
                          0.3 * u);
        y += row;
    }
}

void PaintChannelPreview(QPainter& p, const QRectF& r) {
    Theme::PaintBackdrop(p, r);
    const qreal u = r.width() / 40.0;
    // Four by three tiles, the first few filled, the rest faint placeholders.
    const int cols = 4;
    const int rows = 3;
    const qreal gap = 1.2 * u;
    const QRectF grid(r.left() + 2.5 * u, r.top() + 2.5 * u, r.width() - 5 * u, r.height() * 0.72);
    const qreal tw = (grid.width() - gap * (cols - 1)) / cols;
    const qreal th = (grid.height() - gap * (rows - 1)) / rows;
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            const int i = y * cols + x;
            QRectF tile(grid.left() + x * (tw + gap), grid.top() + y * (th + gap), tw, th);
            if (i < 7) {
                Theme::PaintGlass(p, tile, u * 1.2, Theme::Glass(), Theme::GlassEdge(), 1);
                QRectF art = tile.adjusted(u * 0.6, u * 0.6, -u * 0.6, -u * 0.6);
                QLinearGradient g(art.topLeft(), art.bottomRight());
                g.setColorAt(0.0, QColor::fromHsv((i * 41 + 190) % 360, 110, 220));
                g.setColorAt(1.0, QColor::fromHsv((i * 41 + 230) % 360, 140, 150));
                QPainterPath path;
                path.addRoundedRect(art, u * 0.8, u * 0.8);
                p.fillPath(path, g);
            } else {
                Theme::PaintGlass(p, tile, u * 1.2, Theme::Placeholder(), Theme::GlassEdge(), 1);
            }
        }
    }
    // Bottom bar with round buttons and a clock.
    const QRectF bar(r.left(), r.bottom() - r.height() * 0.2, r.width(), r.height() * 0.2);
    Theme::PaintGlass(p, bar.adjusted(-u, 0, u, u * 2), u * 3, Theme::Glass(), Theme::GlassEdge(), 1);
    p.setPen(Qt::NoPen);
    const qreal button = bar.height() * 0.55;
    for (const qreal x : {bar.left() + 3 * u, bar.right() - 3 * u - button}) {
        Theme::PaintGlass(p, QRectF(x, bar.center().y() - button / 2, button, button), button / 2,
                          Theme::Glass(), Theme::Highlight(), 1.2);
    }
    p.setBrush(Theme::InkSoft());
    p.drawRoundedRect(QRectF(bar.center().x() - 4 * u, bar.center().y() - 0.6 * u, 8 * u, 1.2 * u),
                      0.6 * u, 0.6 * u);
    // Two pointers.
    static constexpr std::array<std::pair<qreal, qreal>, 2> pointers{{{0.38, 0.30}, {0.70, 0.55}}};
    for (int player = 0; player < static_cast<int>(pointers.size()); ++player) {
        const QPointF pos(pointers[player].first, pointers[player].second);
        const QPointF c(r.left() + pos.x() * r.width(), r.top() + pos.y() * r.height());
        QColor glow = Theme::PlayerColor(player);
        glow.setAlpha(90);
        p.setBrush(glow);
        p.drawEllipse(c, u * 1.4, u * 1.4);
        p.setBrush(Theme::PlayerColor(player));
        p.drawEllipse(c, u * 0.6, u * 0.6);
    }
}

} // namespace

StyleChooser::StyleChooser(Settings::LauncherStyle current, Core::HID::HIDCore& hid_core,
                           QWidget* parent)
    : QWidget(parent), navigation(new ControllerNavigation(hid_core, this)) {
    setObjectName(QStringLiteral("channelStyleChooser"));
    // The window's pointer layer reads controllers here too: one route each (see PointerLayer).
    navigation->SetConnectedOnly(true);
    // Sticks as far as they move for player 1 (see OwnSticks).
    navigation->SetStickReader(OwnSticks::ForNavigation(hid_core));
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    const auto it = std::find(Order.begin(), Order.end(), current);
    selected = it == Order.end() ? 0 : static_cast<int>(it - Order.begin());
    AnnounceSelection();
    // Queued: the controller reports presses while holding its own lock, and acting on one
    // (reconnecting players, opening settings, starting a game) takes that lock again.
    // A key from a controller another player owns acts for that player, through the pointers.
    const auto from = &ControllerNavigation::TriggerKeyboardEventFrom;
    connect(navigation, from, this, [this](Qt::Key key, int input, int records) {
        if (!PointerLayer::NavigationKeyOwned(input, records)) {
            return;
        }
        if (isVisible() && isActiveWindow()) {
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
            keyPressEvent(&press);
        }
    }, Qt::QueuedConnection);
    if (parent) {
        parent->installEventFilter(this);
        setGeometry(parent->rect());
    }
    raise();
    show();
    setFocus(Qt::OtherFocusReason);
}

StyleChooser::~StyleChooser() {
    navigation->UnloadController();
    // Not a child of this chooser (ControllerNavigation keeps no parent).
    delete navigation;
}

void StyleChooser::PaintPreview(QPainter& painter, const QRectF& area,
                                Settings::LauncherStyle style) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath clip;
    clip.addRoundedRect(area, 10, 10);
    painter.setClipPath(clip);
    switch (style) {
    case Settings::LauncherStyle::Spotlight:
        PaintSpotlightPreview(painter, area);
        break;
    case Settings::LauncherStyle::Classic:
        PaintBasicPreview(painter, area);
        break;
    case Settings::LauncherStyle::Channel:
        PaintChannelPreview(painter, area);
        break;
    }
    painter.restore();
}

bool StyleChooser::eventFilter(QObject* watched, QEvent* event) {
    if (watched == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(parentWidget()->rect());
    }
    return QWidget::eventFilter(watched, event);
}

QRect StyleChooser::CardRect(int index) const {
    const int count = static_cast<int>(Order.size());
    const int margin = std::max(24, Canvas::IWidth(this) / 20);
    const int gap = std::max(16, Canvas::IWidth(this) / 40);
    const int card_w = std::min((Canvas::IWidth(this) - 2 * margin - gap * (count - 1)) / count, 520);
    const int card_h = card_w * 9 / 16 + 96;
    const int total = card_w * count + gap * (count - 1);
    const int left = (Canvas::IWidth(this) - total) / 2;
    const int top = std::max(Canvas::IHeight(this) / 2 - card_h / 2 + 10, 150);
    return QRect(left + index * (card_w + gap), top, card_w, card_h);
}

int StyleChooser::CardAt(QPoint position) const {
    // The selected card is drawn 6 larger all round: it answers clicks there too.
    if (selected >= 0 && selected < static_cast<int>(Order.size()) &&
        CardRect(selected).adjusted(-6, -6, 6, 6).contains(position)) {
        return selected;
    }
    for (int i = 0; i < static_cast<int>(Order.size()); ++i) {
        if (CardRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

void StyleChooser::AnnounceSelection() {
    const auto style = Order[static_cast<std::size_t>(selected)];
    setAccessibleName(tr("Home screen: %1, %2 of %3")
                          .arg(StyleName(style))
                          .arg(selected + 1)
                          .arg(static_cast<int>(Order.size())));
    setAccessibleDescription(StyleDetail(style) + QLatin1Char(' ') +
                             tr("Enter chooses it; the arrows move to the others."));
}

void StyleChooser::Choose(int index) {
    if (done || index < 0 || index >= static_cast<int>(Order.size())) {
        return;
    }
    done = true;
    navigation->UnloadController();
    emit Chosen(Order[static_cast<std::size_t>(index)]);
    hide();
    deleteLater();
}

void StyleChooser::keyPressEvent(QKeyEvent* event) {
    const int count = static_cast<int>(Order.size());
    switch (event->key()) {
    case Qt::Key_Left:
    case Qt::Key_Up:
    case Qt::Key_Backtab:
        selected = (selected + count - 1) % count;
        AnnounceSelection();
        update();
        break;
    case Qt::Key_Right:
    case Qt::Key_Down:
    case Qt::Key_Tab:
        selected = (selected + 1) % count;
        AnnounceSelection();
        update();
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        // A held key's repeat doesn't choose.
        if (!event->isAutoRepeat()) {
            Choose(selected);
        }
        break;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    event->accept();
}

void StyleChooser::mouseMoveEvent(QMouseEvent* event) {
    const int card = CardAt(Canvas::Map(this, event->position()));
    if (card != hovered) {
        hovered = card;
        if (card >= 0) {
            selected = card;
            AnnounceSelection();
        }
        setCursor(card >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
        update();
    }
}

void StyleChooser::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        Choose(CardAt(Canvas::Map(this, event->position())));
    }
}

void StyleChooser::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    Theme::PaintBackdrop(p, Canvas::Rect(this));

    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(30, 700));
    const int title_y = std::max(CardRect(0).top() - 120, 24);
    p.drawText(QRect(0, title_y, Canvas::IWidth(this), 44), Qt::AlignCenter, tr("Choose your home screen"));
    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(15, 500));
    p.drawText(QRect(0, title_y + 46, Canvas::IWidth(this), 26), Qt::AlignCenter,
               tr("You can change it any time in Settings → General → Interface."));

    for (int i = 0; i < static_cast<int>(Order.size()); ++i) {
        const auto style = Order[static_cast<std::size_t>(i)];
        const bool active = i == selected;
        QRectF card = CardRect(i);
        if (active) {
            card.adjust(-6, -6, 6, 6);
        }
        Theme::PaintGlass(p, card, 18, Theme::Glass(),
                          active ? Theme::Highlight() : Theme::GlassEdge(), active ? 3.0 : 1.5);
        const QRectF preview = card.adjusted(14, 14, -14, -(card.height() - 14 - (card.width() - 28) * 9 / 16));
        PaintPreview(p, preview, style);
        p.setPen(Theme::Ink());
        p.setFont(Theme::Font(20, 700));
        p.drawText(QRectF(card.left() + 18, preview.bottom() + 10, card.width() - 36, 30),
                   Qt::AlignLeft | Qt::AlignVCenter, StyleName(style));
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(13, 500));
        p.drawText(QRectF(card.left() + 18, preview.bottom() + 40, card.width() - 36, 40),
                   Qt::AlignLeft | Qt::AlignTop | Qt::TextWordWrap, StyleDetail(style));
    }

    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(13, 500));
    p.drawText(QRect(0, Canvas::IHeight(this) - 48, Canvas::IWidth(this), 24), Qt::AlignCenter,
               tr("Arrows or d-pad to move · Enter or A to choose"));
}

} // namespace Channel
