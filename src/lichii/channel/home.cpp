// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <functional>
#include <numbers>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <QAction>
#include <QApplication>
#include <QByteArray>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHash>
#include <QIcon>
#include <QKeyEvent>
#include <QLineF>
#include <QLocale>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRadialGradient>
#include <QRandomGenerator>
#include <QScopeGuard>
#include <QSet>
#include <QStandardItemModel>
#include <QWheelEvent>
#include <QtConcurrent/QtConcurrentRun>

#include "common/param_package.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "frontend_common/play_time_manager.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/main.h"
#include "lichii/channel/canvas.h"
#include "lichii/channel/channel_art.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/controllers_page.h"
#include "lichii/channel/dialog_keys.h"
#include "lichii/channel/home.h"
#include "lichii/channel/intro.h"
#include "lichii/channel/motion.h"
#include "lichii/channel/music.h"
#include "lichii/channel/order.h"
#include "lichii/channel/own_sticks.h"
#include "lichii/channel/path_case.h"
#include "lichii/channel/players.h"
#include "lichii/channel/pointer_layer.h"
#include "lichii/channel/sounds.h"
#include "lichii/channel/users_page.h"
#include "lichii/game/artwork_image.h"
#include "lichii/game/game_list.h"
#include "lichii/spotlight/hero_art.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/util/controller_navigation.h"
#include "network/announce_multiplayer_session.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/game_list/game_list_p.h"
#include "qt_common/qt_common.h"

namespace Channel {

namespace {

constexpr int HeaderHeight = 116; // Room for the user's picture with the name under it.
constexpr int BarHeight = 112;
constexpr int IconBarHeight = 96;
constexpr qreal BarIconSize = 68;

bool BarIcons() {
    return UISettings::values.channel_bar_icons.GetValue();
}

int CurrentBarHeight() {
    return BarIcons() ? IconBarHeight : BarHeight;
}
constexpr int Gap = 20;
constexpr int ArrowSize = 56;

QPixmap DecorationOf(const QStandardItem* item) {
    const QVariant data = item->data(Qt::DecorationRole);
    if (data.canConvert<QPixmap>()) {
        return data.value<QPixmap>();
    }
    if (data.canConvert<QIcon>()) {
        return data.value<QIcon>().pixmap(256, 256);
    }
    return {};
}

void CollectGames(const QStandardItem* parent, QList<Tile>& out, QSet<QString>& seen) {
    for (int row = 0; row < parent->rowCount(); ++row) {
        const QStandardItem* item = parent->child(row);
        if (item == nullptr) {
            continue;
        }
        const auto type = item->data(GameListItem::TypeRole).value<GameListItemType>();
        if (type == GameListItemType::Game) {
            const QString path = item->data(GameListItemPath::FullPathRole).toString();
            if (path.isEmpty() || seen.contains(path)) {
                continue;
            }
            seen.insert(path);
            Tile tile{
                .path = path,
                .program_id = item->data(GameListItemPath::ProgramIdRole).toULongLong(),
                .title = item->data(GameListItemPath::TitleRole).toString(),
                .icon = DecorationOf(item),
                .has_icon = item->data(GameListItemPath::HasIconRole).toBool(),
                .version = item->data(GameListItemPath::VersionRole).toString(),
            };
            out.append(std::move(tile));
        } else if (item->hasChildren()) {
            CollectGames(item, out, seen);
        }
    }
}

// Whether names inside the folder ignore letter case, asked of the file system inside it. Only
// a folder that could be judged is remembered: a missing or empty one is asked again later.
bool FolderIgnoresCase(const QString& folder) {
#if defined(_WIN32) || defined(__APPLE__)
    constexpr bool usual = true; // What these systems' folders do unless set up otherwise.
#else
    constexpr bool usual = false;
#endif
    static QHash<QString, bool> known;
    if (const auto it = known.constFind(folder); it != known.cend()) {
        return *it;
    }
    const QDir dir(folder);
    if (!dir.exists()) {
        return usual;
    }
    std::vector<std::string> names;
    for (const QString& name :
         dir.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        names.push_back(name.toStdString());
    }
    const std::optional<bool> ignores =
        PathCase::LookupIgnoresCase(names, [&dir](const std::string& name) {
            return QFileInfo::exists(dir.filePath(QString::fromStdString(name)));
        });
    if (!ignores) {
        return usual;
    }
    known.insert(folder, *ignores);
    return *ignores;
}

// Paths compare the same however their separators were written, and each part's letter case
// where the folder holding it ignores case.
QString PathKey(const QString& path) {
    const QString clean = QDir::cleanPath(QDir::fromNativeSeparators(path));
    const qsizetype slash = clean.lastIndexOf(u'/');
    if (slash < 0 || slash == clean.size() - 1) {
        // A root or a bare name. Windows drive letters ignore case.
#ifdef _WIN32
        return clean.toCaseFolded();
#else
        return clean;
#endif
    }
    QString folder = clean.left(slash);
    if (folder.isEmpty() || folder.endsWith(u':')) {
        folder += u'/';
    }
    const QString name = clean.mid(slash + 1);
    const QString folder_key = PathKey(folder);
    const QString name_key = FolderIgnoresCase(folder) ? name.toCaseFolded() : name;
    return folder_key.endsWith(u'/') ? QString(folder_key + name_key)
                                     : QString(folder_key + u'/' + name_key);
}

// Fills rect with the picture, cropped to its shape; scaled once and kept in the picture cache.
void PaintCover(QPainter& p, const QRectF& rect, const QPixmap& image) {
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    // The converted picture is cached by the pixmap's key, so it isn't converted every frame.
    const QString key = QStringLiteral("chsrc:%1").arg(image.cacheKey());
    static QHash<QString, QImage> converted;
    auto it = converted.find(key);
    if (it == converted.end()) {
        if (converted.size() > 512) {
            converted.clear();
        }
        it = converted.insert(key, image.toImage());
    }
    Theme::PaintCached(p, rect, *it);
}

void PaintCover(QPainter& p, const QRectF& rect, const QImage& image) {
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    Theme::PaintCached(p, rect, image);
}

// Draws a game's tile picture into rect: the same icon the Lichii library shows, on a blurred wash
// of itself; the paused frame of a suspended game instead when given.
void PaintTileArt(QPainter& p, const QRectF& rect, const Tile& tile, qreal radius,
                  const QImage& override_frame = {}) {
    p.save();
    QPainterPath clip;
    clip.addRoundedRect(rect, radius, radius);
    p.setClipPath(clip, Qt::IntersectClip);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    const QImage moving = override_frame.isNull() ? Art::Player::Instance().Icon(tile.program_id)
                                                  : QImage{};
    if (!override_frame.isNull()) {
        PaintCover(p, rect, override_frame);
    } else if (!moving.isNull()) {
        // A moving icon (GIF) picked in Settings > Artwork.
        PaintCover(p, rect, moving);
    } else if (tile.has_icon && !tile.icon.isNull()) {
        // The icon fills the whole tile, trimmed at the edges to the tile's shape.
        PaintCover(p, rect, tile.icon);
    } else {
        ArtworkImage::PaintMissingArt(p, rect, radius);
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(13, 650));
        p.drawText(rect.adjusted(10, 10, -10, -10), Qt::AlignCenter | Qt::TextWordWrap, tile.title);
    }
    p.restore();
}

// Draws a game's banner picture: the wide art the Lichii home shows behind a game, painted the
// same way; its icon on a tint when it has none.
void PaintBannerArt(QPainter& p, const QRectF& rect, const Tile& tile, const QImage& frame) {
    p.save();
    p.setClipRect(rect, Qt::IntersectClip);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    QImage art = Art::Player::Instance().Banner(tile.program_id);
    if (art.isNull()) {
        art = Spotlight::HeroArt::Instance().Image(tile.program_id);
    }
    if (!frame.isNull()) {
        PaintCover(p, rect, frame);
    } else if (!art.isNull()) {
        // The banner fills the whole screen.
        PaintCover(p, rect, art);
    } else {
        QColor tint = Spotlight::HeroArt::Tint(tile.icon);
        tint.setAlpha(255);
        QLinearGradient wash(rect.topLeft(), rect.bottomRight());
        wash.setColorAt(0.0, tint.lighter(140));
        wash.setColorAt(1.0, tint.darker(170));
        p.fillRect(rect, wash);
        if (!tile.icon.isNull()) {
            // No banner: the icon fills the screen instead.
            PaintCover(p, rect, tile.icon);
        }
    }
    p.restore();
}

// What a tile shows, drawn into the given rectangle.
using Content = std::function<void(QPainter&, const QRectF&)>;

// Draws what content paints into rect with a TV effect at progress t (0..1) applied.
// see_through: an empty set, so the effect is drawn in faint white and grey over the glass
// instead of solid black and colour.
void PaintWithEffect(QPainter& p, const QRectF& rect, qreal radius, const Content& content,
                     TileEffect::Kind kind, qreal t, qreal dpr, bool see_through = false) {
    if (kind == TileEffect::Kind::None || rect.width() < 4 || rect.height() < 4) {
        content(p, rect);
        return;
    }
    // Strength rises and falls over the effect so it never snaps in or out.
    const qreal strength = std::sin(t * std::numbers::pi);
    QImage buffer((rect.size() * dpr).toSize(), QImage::Format_ARGB32_Premultiplied);
    buffer.setDevicePixelRatio(dpr);
    buffer.fill(Qt::transparent);
    {
        QPainter b(&buffer);
        b.setRenderHint(QPainter::Antialiasing);
        content(b, QRectF(QPointF(0, 0), rect.size()));
    }
    auto* random = QRandomGenerator::global();
    p.save();
    QPainterPath clip;
    clip.addRoundedRect(rect, radius, radius);
    p.setClipPath(clip, Qt::IntersectClip);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    const qreal w = rect.width();
    const qreal h = rect.height();
    switch (kind) {
    case TileEffect::Kind::Wobble: {
        // A small sideways shiver, like a set with a loose cable.
        const qreal dx = std::sin(t * 7 * std::numbers::pi) * 3.5 * strength;
        p.drawImage(rect.translated(dx, 0), buffer);
        break;
    }
    case TileEffect::Kind::Glitch: {
        // A few horizontal bands slip sideways, with a tinted ghost.
        p.drawImage(rect, buffer);
        const int bands = 2 + random->bounded(3);
        for (int i = 0; i < bands; ++i) {
            const qreal bh = h * (0.04 + random->bounded(0.12));
            const qreal by = random->bounded(std::max(1.0, h - bh));
            const qreal dx = (random->bounded(2) ? 1 : -1) * (4 + random->bounded(10.0)) * strength;
            const QRectF source(0, by, w, bh);
            p.drawImage(QRectF(rect.left() + dx, rect.top() + by, w, bh), buffer,
                        QRectF(source.topLeft() * dpr, source.size() * dpr));
        }
        p.setOpacity(0.18 * strength);
        p.setCompositionMode(QPainter::CompositionMode_Plus);
        p.fillRect(rect.translated(3 * strength, 0),
                   see_through ? QColor(255, 255, 255, 120) : QColor(255, 0, 60));
        p.setCompositionMode(QPainter::CompositionMode_SourceOver);
        p.setOpacity(1.0);
        break;
    }
    case TileEffect::Kind::Static: {
        // A flicker of snow and scanlines over the picture.
        p.drawImage(rect, buffer);
        p.setPen(Qt::NoPen);
        const int specks = static_cast<int>(w * h / 260);
        for (int i = 0; i < specks; ++i) {
            const int grey = random->bounded(256);
            p.setBrush(QColor(grey, grey, grey, static_cast<int>(90 * strength)));
            p.drawRect(QRectF(rect.left() + random->bounded(w), rect.top() + random->bounded(h),
                              2, 2));
        }
        p.setPen(QPen(see_through ? QColor(255, 255, 255, static_cast<int>(28 * strength))
                                  : QColor(0, 0, 0, static_cast<int>(60 * strength)),
                      1));
        for (qreal y = rect.top(); y < rect.bottom(); y += 3) {
            p.drawLine(QPointF(rect.left(), y), QPointF(rect.right(), y));
        }
        break;
    }
    case TileEffect::Kind::Roll: {
        // The picture rolls up once, the way an old set loses its vertical hold.
        const qreal shift = std::fmod(t * h, h);
        p.drawImage(rect.translated(0, -shift), buffer);
        p.drawImage(rect.translated(0, h - shift), buffer);
        p.fillRect(QRectF(rect.left(), rect.top() + h - shift - 3, w, 6),
                   see_through ? QColor(255, 255, 255, 70) : QColor(0, 0, 0, 120));
        break;
    }
    case TileEffect::Kind::PowerCycle: {
        // The set switches off - the picture squeezes to a line, then a dot - and comes back on.
        const QPointF c = rect.center();
        if (see_through) {
            // An empty set dims a little rather than going black.
            p.fillRect(rect, QColor(128, 128, 128, 40));
        } else {
            p.fillRect(rect, Theme::Light() ? QColor(0x24, 0x28, 0x30) : QColor(8, 9, 12));
        }
        const auto line = [&](qreal width_part, qreal thickness, int alpha) {
            p.fillRect(QRectF(c.x() - w * width_part / 2, c.y() - thickness / 2, w * width_part,
                              thickness),
                       QColor(255, 255, 255, alpha));
        };
        const auto squeezed = [&](qreal height_part, int flash) {
            const qreal hh = std::max(2.0, h * height_part);
            const QRectF target(rect.left(), c.y() - hh / 2, w, hh);
            p.drawImage(target, buffer);
            p.fillRect(target, QColor(255, 255, 255, flash));
        };
        if (t < 0.22) {
            const qreal k = t / 0.22;
            squeezed(1.0 - k, static_cast<int>(150 * k));
        } else if (t < 0.36) {
            line(std::max(0.02, 1.0 - (t - 0.22) / 0.14), 2.5, 235);
        } else if (t < 0.5) {
            const qreal k = 1.0 - (t - 0.36) / 0.14;
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(255, 255, 255, static_cast<int>(255 * k)));
            p.drawEllipse(c, 2.5 + 2 * k, 2.5 + 2 * k);
        } else if (t < 0.68) {
            // Dark for a moment.
        } else if (t < 0.78) {
            line((t - 0.68) / 0.1, 2.5, 220);
        } else {
            const qreal k = (t - 0.78) / 0.22;
            squeezed(k, static_cast<int>(110 * (1.0 - k)));
        }
        break;
    }
    case TileEffect::Kind::None:
        break;
    }
    p.restore();
}

void PaintArtWithEffect(QPainter& p, const QRectF& rect, const Tile& tile, qreal radius,
                        const QImage& frame, TileEffect::Kind kind, qreal t, qreal dpr) {
    PaintWithEffect(
        p, rect, radius,
        [&](QPainter& painter, const QRectF& area) {
            PaintTileArt(painter, area, tile, painter.device() == p.device() ? radius : 0, frame);
        },
        kind, t, dpr);
}

// What an empty slot shows while its set flickers: a faint see-through veil with soft snow, so
// the glass and the background stay visible.
void PaintEmptyScreen(QPainter& p, const QRectF& rect) {
    p.fillRect(rect, Theme::Light() ? QColor(120, 128, 140, 36) : QColor(255, 255, 255, 18));
    auto* random = QRandomGenerator::global();
    p.setPen(Qt::NoPen);
    const int specks = static_cast<int>(rect.width() * rect.height() / 500);
    for (int i = 0; i < specks; ++i) {
        const int grey = 150 + random->bounded(106);
        p.setBrush(QColor(grey, grey, grey, 60));
        p.drawRect(QRectF(rect.left() + random->bounded(rect.width()),
                          rect.top() + random->bounded(rect.height()), 2, 2));
    }
}

constexpr QLatin1StringView BlankPrefix{"#blank"};

// An empty place in the grid: a tile without a game.
bool IsBlank(const Tile& tile) {
    return tile.path.startsWith(BlankPrefix);
}

// Two little legs under a tile, swinging with `stride`.
void PaintLegs(QPainter& p, const QRectF& r, qreal length, qreal stride) {
    const QColor ink = Theme::Ink();
    p.save();
    for (int leg = 0; leg < 2; ++leg) {
        const QPointF hip(r.left() + r.width() * (leg ? 0.68 : 0.32), r.bottom() - 6);
        const qreal swing = (leg ? -1.0 : 1.0) * std::sin(stride) * 0.55;
        const QPointF foot = hip + QPointF(std::sin(swing) * length, std::cos(swing) * length);
        p.setPen(QPen(ink, 7, Qt::SolidLine, Qt::RoundCap));
        p.drawLine(hip, foot);
        p.setPen(Qt::NoPen);
        p.setBrush(ink);
        p.drawEllipse(QRectF(foot.x() - 9, foot.y() - 4, 18, 9));
    }
    p.restore();
}

// An outline chat bubble, the glyph of the Discord button.
void PaintBubble(QPainter& p, const QRectF& r, const QColor& color) {
    p.save();
    p.setPen(QPen(color, 2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    const QRectF body(r.left(), r.top(), r.width(), r.height() * 0.78);
    QPainterPath bubble;
    bubble.addRoundedRect(body, body.height() * 0.4, body.height() * 0.4);
    p.drawPath(bubble);
    QPainterPath tail;
    tail.moveTo(body.left() + body.width() * 0.28, body.bottom() - 1);
    tail.lineTo(body.left() + body.width() * 0.18, r.bottom());
    tail.lineTo(body.left() + body.width() * 0.46, body.bottom() - 1);
    p.drawPath(tail);
    const qreal dot = body.height() * 0.11;
    p.setPen(Qt::NoPen);
    p.setBrush(color);
    for (int i = -1; i <= 1; ++i) {
        p.drawEllipse(QPointF(body.center().x() + i * body.width() * 0.22, body.center().y()), dot,
                      dot);
    }
    p.restore();
}

bool IsEscape(QEvent* event) {
    return event->type() == QEvent::ShortcutOverride &&
           static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape;
}

} // namespace

namespace {
// Players in public multiplayer rooms, looked up once each time Lichii starts: -1 until known.
std::atomic<int> online_players{-1};
}

Home::Home(GameList* games_, const PlayTime::PlayTimeManager& playtime_,
           Core::HID::HIDCore& hid_core_, QWidget* parent)
    : QWidget(parent), games(games_), playtime(playtime_),
      navigation(new ControllerNavigation(hid_core_, this)), hid_core(hid_core_) {
    setObjectName(QStringLiteral("channelHome"));
    // Every controller has one route here (see PointerLayer::Poll): records that aren't connected
    // keep their mappings but feed nothing, so their controllers can act for another player.
    navigation->SetConnectedOnly(true);
    // Sticks as far as they move for player 1 (see OwnSticks).
    navigation->SetStickReader(OwnSticks::ForNavigation(hid_core_));
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);

    rebuild_timer.setSingleShot(true);
    rebuild_timer.setInterval(120);
    music_timer.setSingleShot(true);
    music_timer.setInterval(700);
    connect(&music_timer, &QTimer::timeout, this, &Home::PlayChosenMusic);
    Theme::ApplyCacheLimit();
    hold_timer.setSingleShot(true);
    hold_timer.setInterval(550);
    connect(&hold_timer, &QTimer::timeout, this, [this] {
        const int tile = hold_tile;
        const QString path = hold_path;
        const HoldSource source = hold_source;
        CancelHold();
        if (!HeldTileStill(tile, path) || (source == HoldSource::Pad && !PadEnterHeld())) {
            return;
        }
        // The held tile is the one picked up, wherever another pointer moved the focus.
        Select(tile);
        StartEditing();
        // The held tile is picked up straight away, unless it is the first, which stays put.
        carrying = tile != 0;
        mouse_dragging = carrying && source == HoldSource::Mouse;
        drag_pos = press_pos;
        Announce(); // Select() spoke before the tile was picked up.
    });
    hold_poll.setInterval(30);
    connect(&hold_poll, &QTimer::timeout, this, [this] {
        if (hold_source == HoldSource::Pad && !PadEnterHeld()) {
            HoldReleased();
        }
    });
    connect(&rebuild_timer, &QTimer::timeout, this, &Home::Rebuild);
    auto* model = games->GetModel();
    connect(model, &QAbstractItemModel::rowsInserted, this, &Home::ScheduleRebuild);
    connect(model, &QAbstractItemModel::rowsRemoved, this, &Home::ScheduleRebuild);
    connect(model, &QAbstractItemModel::modelReset, this, &Home::ScheduleRebuild);
    connect(model, &QAbstractItemModel::dataChanged, this, &Home::ScheduleRebuild);
    connect(&Spotlight::HeroArt::Instance(), &Spotlight::HeroArt::Ready, this,
            qOverload<>(&QWidget::update));
    connect(&Art::Player::Instance(), &Art::Player::FrameChanged, this,
            qOverload<>(&QWidget::update));

    clock_timer.setInterval(15000);
    connect(&clock_timer, &QTimer::timeout, this, qOverload<>(&QWidget::update));
    clock_timer.start();

    grow.setStartValue(0.0);
    grow.setEndValue(1.0);
    grow.setDuration(140);
    grow.setEasingCurve(QEasingCurve::OutCubic);
    connect(&grow, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
    slide.setStartValue(1.0);
    slide.setEndValue(0.0);
    slide.setDuration(220);
    slide.setEasingCurve(QEasingCurve::OutCubic);
    connect(&slide, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));

    // Drag strip along the header and the window buttons, for a window that is not full screen.
    drag_bar = new Spotlight::WindowDragBar(this);
    controls_bar = new Spotlight::WindowDragBar(this);
    auto* controls_row = new QHBoxLayout(controls_bar);
    controls_row->setContentsMargins(0, 4, 8, 0);
    controls_row->addStretch();
    controls_bar->AddWindowControls(controls_row);
    drag_bar->hide();
    controls_bar->hide();

    pad_watch.setInterval(1500);
    connect(&pad_watch, &QTimer::timeout, this, [this] { CheckPlayerOne(); });
    pad_watch.start();

    effect_clock.start();
    connect(&effect_timer, &QTimer::timeout, this, &Home::TickEffects);
    effect_timer.start(250);

    // Queued: the controller reports presses while holding its own lock, and acting on one
    // (reconnecting players, opening settings, starting a game) takes that lock again.
    // A key from a controller another player owns acts for that player, through the pointer
    // layer (see PointerLayer::Poll): one press never acts twice.
    const auto from = &ControllerNavigation::TriggerKeyboardEventFrom;
    connect(navigation, from, this, [this](Qt::Key key, int input, int records) {
        if (!PointerLayer::NavigationKeyOwned(input, records)) {
            return;
        }
        if (!isVisible() || (input_allowed && !input_allowed())) {
            return;
        }
        if (intro_page) {
            // Any button skips the startup animation, which is a window of its own in front.
            intro_page->Skip();
            return;
        }
        if (!isActiveWindow()) {
            ForwardToDialog(key);
            return;
        }
        QWidget* target = controllers   ? static_cast<QWidget*>(controllers.data())
                          : users       ? static_cast<QWidget*>(users.data())
                          : multiplayer ? static_cast<QWidget*>(multiplayer.data())
                          : banner      ? static_cast<QWidget*>(banner.data())
                                        : this;
        if (target == this) {
            focus_player = -1;
        }
        QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &press);
    }, Qt::QueuedConnection);

    // Players online in public multiplayer rooms: asked once per start of Lichii, off the GUI
    // thread. Nothing shows when the lobby can't be reached.
    static std::atomic<bool> online_asked{false};
    if (!online_asked.exchange(true)) {
        auto* watcher = new QFutureWatcher<void>(this);
        connect(watcher, &QFutureWatcher<void>::finished, this, [this, watcher] {
            watcher->deleteLater();
            update();
        });
        watcher->setFuture(QtConcurrent::run([] {
            Core::AnnounceMultiplayerSession session;
            const auto rooms = session.GetRoomList();
            if (rooms.empty()) {
                return;
            }
            int players = 0;
            for (const auto& room : rooms) {
                players += static_cast<int>(room.members.size());
            }
            online_players = players;
        }));
    }
    Rebuild();
}

void Home::ForwardToDialog(Qt::Key key) {
    // A settings window opened from the Channel home: the controller moves through its options.
    SendKeyToDialog(window(), key);
}

Home::~Home() {
    // The intro is a window of its own that reads this page's logo position.
    delete intro_page.data();
    Music::SetHome(false);
    navigation->UnloadController();
    // Not a child of this page (ControllerNavigation keeps no parent).
    delete navigation;
}

void Home::SetInputAllowed(std::function<bool()> allowed) {
    input_allowed = std::move(allowed);
}

void Home::SetPointerHooks(PointerHooks hooks) {
    pointer_hooks = std::move(hooks);
}

void Home::ScheduleRebuild() {
    rebuild_timer.start();
}

void Home::Refresh() {
    ScheduleRebuild();
}

void Home::SetCurrentGame(const QString& path) {
    if (current_path == path) {
        return;
    }
    current_path = path;
    Rebuild();
}

void Home::Rebuild() {
    QList<Tile> found;
    QSet<QString> seen;
    CollectGames(games->GetModel()->invisibleRootItem(), found, seen);
    // A suspended game the library doesn't list (opened from a file) gets a tile of its own, the
    // first as the game being played: its banner is where it is resumed or closed.
    if (!suspended_key.isEmpty() &&
        std::none_of(found.cbegin(), found.cend(),
                     [this](const Tile& tile) { return IsSuspendedTile(tile); })) {
        Tile own = suspended_game;
        own.path = suspended_path;
        if (own.title.trimmed().isEmpty()) {
            own.title = QFileInfo(suspended_path).completeBaseName();
        }
        own.has_icon = !own.icon.isNull();
        own.outside_library = true;
        found.append(own);
    }

    std::vector<QString> paths;
    paths.reserve(static_cast<std::size_t>(found.size()));
    for (const auto& tile : found) {
        paths.push_back(PathKey(tile.path));
    }
    std::vector<QString> recent;
    for (const auto& file : UISettings::values.recent_files) {
        recent.push_back(PathKey(file));
    }
    const QString current = current_path.isEmpty() ? QString{} : PathKey(current_path);
    const auto by_title = [&](int a, int b) {
        return QString::localeAwareCompare(found[a].title, found[b].title) < 0;
    };
    const bool auto_order = UISettings::values.channel_auto_order.GetValue();
    const QStringList custom_list = auto_order ? QStringList{} : Art::CustomOrder();
    std::vector<int> order;
    if (!custom_list.isEmpty()) {
        // Arranged by hand: the game being played or suspended, else the last played, stays
        // first; the rest keep their places.
        const std::vector<QString> custom(custom_list.begin(), custom_list.end());
        const QString pinned = !current.isEmpty() ? current
                               : recent.empty()   ? QString{}
                                                  : recent.front();
        order = Order::ArrangeWithGaps(paths, custom, pinned, QString(BlankPrefix), by_title);
    } else {
        order = Order::Arrange(paths, recent, current, auto_order, by_title);
    }
    QList<Tile> next;
    next.reserve(found.size());
    for (const int index : order) {
        if (index < 0) {
            Tile blank;
            blank.path = QString(BlankPrefix);
            next.append(blank);
        } else {
            next.append(found[index]);
        }
    }

    const QString keep = selected >= 0 && selected < tiles.size() ? tiles[selected].path : QString{};
    tiles = std::move(next);
    PadBlanks();
    selected = 0;
    bool kept = false;
    for (int i = 0; i < tiles.size(); ++i) {
        if (tiles[i].path == keep) {
            selected = i;
            kept = true;
            break;
        }
    }
    if (!kept || selected < 1) {
        // The carried tile left the library (the tile focused instead isn't picked up), or now
        // takes the first place, which doesn't move.
        carrying = false;
        mouse_dragging = false;
    }
    page = std::clamp(page, 0, PageCount() - 1);
    if (carrying) {
        // The carried tile stays the focus: the page follows it if it moved.
        page = selected / Grid::PageSize(Shape());
    } else if (zone == Zone::Grid && !tiles.isEmpty() &&
               selected / Grid::PageSize(Shape()) != page) {
        const int entry = Grid::EnterPage(page, 0, static_cast<int>(tiles.size()), Shape());
        if (entry >= 0) {
            selected = entry;
        }
    }
    if (PageCount() <= 1) {
        // A tile that walked off comes back when its page is left: with one page left, now.
        missing_path.clear();
        if (antic.kind == Antic::Kind::Walk || antic.kind == Antic::Kind::Hinge) {
            antic = {};
        }
    } else {
        PageChanged(); // Also back if the refresh moved it to another page.
    }
    // Banners are looked up behind the games shown (the library does so too, and a suspended
    // game's own tile isn't in it); an open banner asks for its own (OpenBanner).
    for (const auto& tile : tiles) {
        if (banner) {
            banner->RefreshVersion(tile);
        }
        if (tile.program_id != 0) {
            Spotlight::HeroArt::Instance().Prefetch(tile.program_id, tile.title);
        }
    }
    Announce();
    update();
}

void Home::SetSuspended(const Tile& game, const QImage& frame) {
    const auto own_tile = [](const Tile& tile) { return tile.outside_library; };
    const bool had_own = std::any_of(tiles.cbegin(), tiles.cend(), own_tile);
    suspended_path = game.path;
    suspended_key = game.path.isEmpty() ? QString{} : PathKey(game.path);
    suspended_game = game;
    suspended_frame = frame;
    // A game the library doesn't list gets its own tile while suspended, and loses it after.
    const bool needs_own = !suspended_key.isEmpty() &&
                           std::none_of(tiles.cbegin(), tiles.cend(), [this](const Tile& tile) {
                               return !tile.outside_library && IsSuspendedTile(tile);
                           });
    if (had_own || needs_own) {
        Rebuild();
        return;
    }
    update();
}

Grid::Shape Home::Shape() const {
    // Five tiles across and three down, like a wall of TV channels; a smaller window drops
    // columns and rows so every tile keeps a usable size.
    // Settings can ask for a number of columns and rows; they still shrink to what fits.
    const QRectF area = GridArea();
    return Grid::FitShape(area.width(), area.height(),
                          UISettings::values.channel_grid_columns.GetValue(),
                          UISettings::values.channel_grid_rows.GetValue(), Gap);
}

bool Home::Compact() const {
    return Canvas::Width(this) < 1000;
}

void Home::UpdateWindowChrome() {
    if (drag_bar == nullptr) {
        return;
    }
    const bool windowed = Spotlight::ClientFrame() && !window()->isFullScreen();
    drag_bar->setVisible(windowed);
    controls_bar->setVisible(windowed);
    chrome_width = 0;
    if (windowed) {
        const QSize controls = controls_bar->sizeHint();
        chrome_width = controls.width() + 10;
        controls_bar->setGeometry(width() - chrome_width, 0, chrome_width,
                                  std::max(controls.height(), 36));
        const qreal scale = Canvas::Scale(this);
        const int drag_left = static_cast<int>(UserNameRect().right() * scale) + 8;
        drag_bar->setGeometry(
            drag_left, 0,
            std::max(0, static_cast<int>(DiscordRect().left() * scale) - 8 - drag_left),
            static_cast<int>(HeaderHeight * scale));
        drag_bar->raise();
        controls_bar->raise();
    }
}

int Home::PageCount() const {
    return Grid::PageCount(static_cast<int>(tiles.size()), Shape());
}

QRectF Home::GridArea() const {
    // Tiles sit a little smaller than the space allows, with more room around them.
    const qreal margin_x = std::max(28.0 + ArrowSize, Canvas::Width(this) * 0.11);
    return QRectF(margin_x, HeaderHeight + 8, Canvas::Width(this) - 2 * margin_x,
                  Canvas::Height(this) - CurrentBarHeight() - HeaderHeight - 72);
}

QRectF Home::BarArea() const {
    const int bar_height = CurrentBarHeight();
    return QRectF(0, Canvas::Height(this) - bar_height, Canvas::Width(this), bar_height);
}

QRectF Home::TileRect(int slot) const {
    const auto shape = Shape();
    const QRectF area = GridArea();
    const qreal tile_w = (area.width() - Gap * (shape.columns - 1)) / shape.columns;
    const qreal shape_ratio =
        std::clamp(UISettings::values.channel_tile_height.GetValue(), 40, 100) / 100.0;
    const qreal tile_h = std::min(tile_w * shape_ratio,
                                  (area.height() - Gap * (shape.rows - 1)) / shape.rows);
    const qreal used_h = tile_h * shape.rows + Gap * (shape.rows - 1);
    const qreal top = area.top() + (area.height() - used_h) / 2;
    const int col = slot % shape.columns;
    const int row = slot / shape.columns;
    return QRectF(area.left() + col * (tile_w + Gap), top + row * (tile_h + Gap), tile_w, tile_h);
}

QRectF Home::ArrowRect(bool left) const {
    const QRectF area = GridArea();
    const qreal cx = left ? area.left() / 2 : (Canvas::Width(this) + area.right()) / 2;
    return QRectF(cx - ArrowSize / 2.0, area.center().y() - ArrowSize / 2.0, ArrowSize, ArrowSize);
}

QRectF Home::UserRect() const {
    const qreal margin = std::max(32.0, Canvas::Width(this) * 0.04);
    const qreal size = 66;
    return QRectF(margin + 26, 12, size, size);
}

QRectF Home::UserNameRect() const {
    const QRectF user = UserRect();
    return QRectF(user.center().x() - 60, user.bottom() + 4, 120, 20);
}

QRectF Home::OnlineRect() const {
    const QRectF discord = DiscordRect();
    const qreal w = Canvas::Width(this) < 640 ? 0 : 150;
    return QRectF(discord.left() - 12 - w, discord.top(), w, discord.height());
}

QRectF Home::DiscordRect() const {
    const qreal margin = std::max(32.0, Canvas::Width(this) * 0.04);
    const qreal w = Canvas::Width(this) < 640 ? 54 : 150; // Just the bubble on a very narrow window.
    const qreal h = 44;
    // Level with the middle of the user's picture.
    return QRectF(Canvas::Width(this) - margin - chrome_width / Canvas::Scale(this) - w,
                  UserRect().center().y() - h / 2, w, h);
}

QRectF Home::BarButtonRect(int button) const {
    const QRectF bar = BarArea();
    if (BarIcons()) {
        // Just round icons: two at each side, or spread evenly on a narrow window.
        const qreal s = BarIconSize;
        const qreal y = bar.center().y() - s / 2 + 2;
        if (Compact()) {
            const qreal each = Canvas::Width(this) / 4.0;
            return QRectF(each * (button + 0.5) - s / 2, y, s, s);
        }
        const qreal margin = std::max(32.0, Canvas::Width(this) * 0.04);
        const qreal gap = 22;
        switch (static_cast<BarButton>(button)) {
        case BarButton::Settings:
            return QRectF(margin, y, s, s);
        case BarButton::Controllers:
            return QRectF(margin + s + gap, y, s, s);
        case BarButton::AddFolder:
            return QRectF(Canvas::Width(this) - margin - 2 * s - gap, y, s, s);
        case BarButton::Multiplayer:
            return QRectF(Canvas::Width(this) - margin - s, y, s, s);
        case BarButton::Count:
            break;
        }
        return {};
    }
    const qreal h = 64;
    const qreal w = std::clamp(Canvas::Width(this) * 0.12, 120.0, 220.0);
    const qreal y = bar.center().y() - h / 2 + 6;
    const qreal margin = std::max(32.0, Canvas::Width(this) * 0.04);
    if (Compact()) {
        // No clock: the four buttons share the bar evenly.
        const qreal side = std::max(12.0, Canvas::Width(this) * 0.03);
        const qreal gap = 10;
        const qreal each = (Canvas::Width(this) - 2 * side - 3 * gap) / 4;
        return QRectF(side + button * (each + gap), y, each, h);
    }
    // Two buttons on each side of the clock.
    switch (static_cast<BarButton>(button)) {
    case BarButton::Settings:
        return QRectF(margin, y, w, h);
    case BarButton::Controllers:
        return QRectF(margin + w + 16, y, w, h);
    case BarButton::AddFolder:
        return QRectF(Canvas::Width(this) - margin - 2 * w - 16, y, w, h);
    case BarButton::Multiplayer:
        return QRectF(Canvas::Width(this) - margin - w, y, w, h);
    case BarButton::Count:
        break;
    }
    return {};
}

QString Home::BarLabel(int button) const {
    switch (static_cast<BarButton>(button)) {
    case BarButton::Settings:
        return tr("Settings");
    case BarButton::Controllers:
        return tr("Controllers");
    case BarButton::AddFolder:
        return tr("Add games");
    case BarButton::Multiplayer:
        return tr("Multiplayer");
    case BarButton::Count:
        break;
    }
    return {};
}

QColor Home::FocusColor() const {
    return focus_player >= 0 ? Theme::PlayerColor(focus_player) : Theme::Focus();
}

QRectF Home::LogoRect() const {
    constexpr qreal size = 44;
    return QRectF(UserNameRect().right() + 14, UserRect().center().y() - size / 2, size, size);
}

void Home::StartIntro() {
    static bool shown = false;
    if (shown || !UISettings::values.channel_intro.GetValue()) {
        return;
    }
    shown = true;
    // Its own see-through window over the desktop; the Lichii window fades in under it.
    intro_page = new Intro(window(), [this] {
        const QRect real = Canvas::ToReal(this, LogoRect());
        return QRectF(mapToGlobal(real.topLeft()), QSizeF(real.size()));
    });
    connect(intro_page, &Intro::Finished, this, [this] {
        if (intro_page) {
            intro_page->deleteLater();
            intro_page = nullptr;
        }
        Quiet();
        if (!HasOverlay()) {
            setFocus(Qt::OtherFocusReason);
        }
        update();
    });
    intro_page->show();
    intro_page->raise();
}

bool Home::HasOverlay() const {
    return banner || controllers || multiplayer || users;
}

qreal Home::SlideOffset() const {
    return slide.state() == QAbstractAnimation::Running
               ? slide.currentValue().toReal() * slide_from * Canvas::Width(this) * 0.25
               : 0.0;
}

int Home::TileAt(QPoint position) const {
    const auto shape = Shape();
    const int first = page * Grid::PageSize(shape);
    // Where the tiles show now, also while a page change slides them in.
    const QPointF shown = QPointF(position) - QPointF(SlideOffset(), 0.0);
    for (int slot = 0; slot < Grid::PageSize(shape); ++slot) {
        if (first + slot < tiles.size() && TileRect(slot).contains(shown)) {
            return first + slot;
        }
    }
    return -1;
}

int Home::BarButtonAt(QPoint position) const {
    for (int i = 0; i < static_cast<int>(BarButton::Count); ++i) {
        if (BarButtonRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

void Home::Select(int index) {
    if (tiles.isEmpty()) {
        return;
    }
    index = std::clamp(index, 0, static_cast<int>(tiles.size()) - 1);
    const int new_page = index / Grid::PageSize(Shape());
    if (new_page != page) {
        slide_from = new_page > page ? 1 : -1;
        page = new_page;
        PageChanged();
        slide.setDuration(Motion::Ms(220));
        slide.start();
    }
    if (index != selected || zone != Zone::Grid) {
        selected = index;
        grow.stop();
        grow.start();
        Music::SetGame(0);
        music_timer.start();
    }
    zone = Zone::Grid;
    Announce();
    update();
}

void Home::SetZone(Zone next) {
    if (zone != next) {
        zone = next;
        if (next != Zone::Grid && !banner) {
            music_timer.stop();
            Music::SetGame(0);
        }
        Announce();
        update();
    }
}

void Home::PageBy(int delta) {
    const auto shape = Shape();
    const int next = std::clamp(page + delta, 0, PageCount() - 1);
    if (next == page) {
        return;
    }
    slide_from = next > page ? 1 : -1;
    page = next;
    PageChanged();
    slide.setDuration(Motion::Ms(220));
    slide.start();
    const int entry = Grid::EnterPage(page, selected % Grid::PageSize(shape),
                                      static_cast<int>(tiles.size()), shape);
    if (entry >= 0) {
        if (entry != selected) {
            selected = entry;
            // The newly selected game's music, as Select() does.
            Music::SetGame(0);
            music_timer.start();
        }
    } else {
        Music::SetGame(0);
        music_timer.stop();
        if (zone == Zone::Grid) {
            // An empty screen: the focus waits on the arrow that leads back.
            zone = delta > 0 ? Zone::LeftArrow : Zone::RightArrow;
        }
    }
    Announce();
    update();
}

qint64 Home::FocusKey() const {
    return (static_cast<qint64>(zone) << 40) ^ (static_cast<qint64>(page) << 32) ^
           (static_cast<qint64>(zone == Zone::Bar ? bar_selected : selected) & 0xffffffff);
}

void Home::NoteFocus() {
    const qint64 key = FocusKey();
    if (last_focus_key >= 0 && key != last_focus_key && !HasOverlay()) {
        Sounds::Hover();
    }
    last_focus_key = key;
    Announce();
}

void Home::Announce() {
    QString name;
    QString description;
    if (zone == Zone::Top) {
        name = top_selected == 0 ? tr("Users") : tr("Discord");
    } else if (zone == Zone::LeftArrow) {
        name = tr("Previous page");
    } else if (zone == Zone::RightArrow) {
        name = tr("Next page");
    } else if (zone == Zone::Bar) {
        name = BarLabel(bar_selected);
    } else if (selected < 0 || selected >= tiles.size()) {
        name = tr("No games");
    } else {
        name = tr("%1, tile %2 of %3, page %4 of %5")
                   .arg(IsBlank(tiles[selected]) ? tr("Empty") : tiles[selected].title)
                   .arg(selected + 1)
                   .arg(tiles.size())
                   .arg(page + 1)
                   .arg(PageCount());
        if (carrying) {
            description = tr("Picked up: the arrow keys move it, Enter puts it down.");
        } else if (editing) {
            description = tr("Rearranging: Enter picks the tile up, Escape finishes.");
        } else if (IsSuspendedTile(tiles[selected])) {
            description = tr("Suspended");
        }
    }
    name = tr("Home: %1").arg(name);
    if (accessibleName() != name) {
        setAccessibleName(name);
    }
    if (accessibleDescription() != description) {
        setAccessibleDescription(description);
    }
}

void Home::Activate() {
    Sounds::Click();
    const auto settle = qScopeGuard([this] { last_focus_key = FocusKey(); });
    switch (zone) {
    case Zone::Top:
        if (top_selected == 0) {
            ShowUsers();
        } else {
            emit DiscordRequested();
        }
        break;
    case Zone::Grid:
        if (selected >= 0 && selected < tiles.size() &&
            selected / Grid::PageSize(Shape()) == page && !IsGone(selected) &&
            !IsBlank(tiles[selected])) {
            OpenBanner(selected);
        }
        break;
    case Zone::LeftArrow:
        PageBy(-1);
        break;
    case Zone::RightArrow:
        PageBy(1);
        break;
    case Zone::Bar:
        ActivateBar(bar_selected);
        break;
    }
}

void Home::ActivateBar(int button) {
    switch (static_cast<BarButton>(button)) {
    case BarButton::Settings:
        emit SettingsRequested();
        break;
    case BarButton::Controllers:
        ShowControllers();
        break;
    case BarButton::AddFolder:
        emit AddFolderRequested();
        break;
    case BarButton::Multiplayer:
        emit MultiplayerRequested();
        break;
    case BarButton::Count:
        break;
    }
}

void Home::ShowBanner(const QString& path) {
    // The path may spell the tile's differently (separators, letter case where that is ignored).
    const QString key = PathKey(path);
    for (int i = 0; i < tiles.size(); ++i) {
        if (tiles[i].path == path || PathKey(tiles[i].path) == key) {
            Select(i);
            OpenBanner(i);
            return;
        }
    }
}

constexpr qint64 QuietMs = 400;

static bool IsActivation(const QKeyEvent* event) {
    return event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter ||
           event->key() == Qt::Key_Space;
}

void Home::Quiet() {
    quiet.start();
}

bool Home::Quieted() const {
    return quiet.isValid() && quiet.elapsed() < QuietMs;
}

void Home::CloseBanner() {
    if (banner) {
        Motion::FadeOutAndDelete(banner);
        banner = nullptr;
        music_timer.start();
        Quiet();
    }
    setFocus(Qt::OtherFocusReason);
    update();
}

void Home::ShowControllers() {
    if (controllers) {
        return;
    }
    controllers = new ControllersPage(hid_core, input_subsystem, this);
    controllers->SetEditable(controllers_editable);
    controllers->setGeometry(rect());
    connect(controllers, &ControllersPage::Changed, this, &Home::ControllersChanged);
    connect(controllers, &ControllersPage::InputSettingsRequested, this,
            &Home::ButtonMappingRequested);
    connect(controllers, &ControllersPage::Closed, this, [this] {
        Motion::FadeOutAndDelete(controllers);
        controllers = nullptr;
        Quiet();
        overlay_closed.start();
        if (banner) {
            banner->setFocus(Qt::OtherFocusReason);
        } else {
            setFocus(Qt::OtherFocusReason);
        }
    });
    controllers->show();
    Motion::FadeIn(controllers);
    UpdateWindowChrome();
    controllers->raise();
    controllers->setFocus(Qt::OtherFocusReason);
}

void Home::ShowMultiplayer(QMenu* menu) {
    if (multiplayer || menu == nullptr) {
        return;
    }
    multiplayer = new MultiplayerPanel(menu, this);
    multiplayer->setGeometry(rect());
    connect(multiplayer, &MultiplayerPanel::Closed, this, [this] {
        Motion::FadeOutAndDelete(multiplayer);
        multiplayer = nullptr;
        Quiet();
        overlay_closed.start();
        setFocus(Qt::OtherFocusReason);
        update();
    });
    multiplayer->show();
    Motion::FadeIn(multiplayer);
    UpdateWindowChrome();
    multiplayer->raise();
    multiplayer->setFocus(Qt::OtherFocusReason);
}

void Home::SetControllersEditable(bool editable) {
    // Called on every game state change: an open page is told (and announced) only on a change.
    if (controllers_editable == editable) {
        return;
    }
    controllers_editable = editable;
    if (controllers) {
        controllers->SetEditable(editable);
    }
    if (users) {
        users->SetEditable(editable);
    }
}

void Home::SetGameInFront(bool in_front) {
    if (game_in_front == in_front) {
        return;
    }
    game_in_front = in_front;
    // With the game in its own window the home stays visible behind it: no music over the game.
    Music::SetHome(isVisible() && !game_in_front);
    if (game_in_front) {
        music_timer.stop();
        Music::SetGame(0);
    } else if (isVisible()) {
        music_timer.start();
    }
}

void Home::ShowUsers() {
    if (users) {
        return;
    }
    users = new UsersPage(QtCommon::system->GetProfileManager(), this);
    users->SetEditable(controllers_editable);
    users->setGeometry(rect());
    connect(users, &UsersPage::Changed, this, [this] {
        emit UsersChanged();
        update();
    });
    connect(users, &UsersPage::Closed, this, [this] {
        Motion::FadeOutAndDelete(users);
        users = nullptr;
        Quiet();
        overlay_closed.start();
        setFocus(Qt::OtherFocusReason);
        update();
    });
    users->show();
    Motion::FadeIn(users);
    UpdateWindowChrome();
    users->raise();
    users->setFocus(Qt::OtherFocusReason);
}

bool Home::IsSuspendedTile(const Tile& tile) const {
    return !suspended_key.isEmpty() &&
           (tile.path == suspended_path || PathKey(tile.path) == suspended_key);
}

void Home::OpenBanner(int index) {
    CloseBanner();
    Tile tile = tiles[index];
    const bool suspended = IsSuspendedTile(tile);
    if (suspended) {
        tile.version = suspended_game.version;
    }
    // The library's requests may have pushed this game's art out of the cache: asked for again,
    // it is read back from disk (or looked up) and the banner repaints when it is ready.
    if (tile.program_id != 0) {
        Spotlight::HeroArt::Instance().Request(tile.program_id, tile.title);
    }
    const u64 seconds = tile.program_id ? playtime.GetPlayTime(tile.program_id) : 0;
    const QString played =
        seconds ? tr("Played %1")
                      .arg(QString::fromStdString(
                          PlayTime::PlayTimeManager::GetReadablePlayTime(seconds)))
                : QString{};
    // The banner grows out of the tile it opens from, where it shows, if it is on screen.
    QRectF from;
    if (index / Grid::PageSize(Shape()) == page) {
        from = TileRect(index % Grid::PageSize(Shape())).translated(SlideOffset(), 0.0);
    }
    banner = new Banner(tile, suspended, suspended ? suspended_frame : QImage{}, played, from, this);
    banner->setGeometry(rect());
    const QString path = tile.path;
    const u64 id = tile.program_id;
    connect(banner, &Banner::PlayRequested, this, [this, path, id] {
        if (overlay_closed.isValid() && overlay_closed.elapsed() < 1200) {
            // A press left over from the Controllers or Multiplayer page never starts a game.
            return;
        }
        CloseBanner();
        emit LaunchRequested(path, id);
    });
    connect(banner, &Banner::ResumeRequested, this, [this] {
        CloseBanner();
        emit ResumeRequested();
    });
    connect(banner, &Banner::CloseGameRequested, this, [this] {
        CloseBanner();
        emit CloseSuspendedRequested();
    });
    connect(banner, &Banner::SettingsRequested, this,
            [this, path, id] { emit PerGameSettingsRequested(id, path.toStdString()); });
    connect(banner, &Banner::BackRequested, this, &Home::CloseBanner);
    banner->show();
    UpdateWindowChrome();
    banner->setFocus(Qt::OtherFocusReason);
    music_timer.stop();
    Music::SetGame(id);
}

bool Home::event(QEvent* event) {
    if (event->type() == QEvent::WindowActivate) {
        // Back from a settings window or another program: its last press stays there.
        Quiet();
        // The music settings or a game's music may have changed there, and the colours.
        Music::Refresh();
        Theme::ApplyCacheLimit();
        if (isVisible()) {
            Art::Player::Instance().SetActive(UISettings::values.channel_animated_art.GetValue());
        }
        // The grid size may have changed too.
        PadBlanks();
        if (!tiles.isEmpty() && zone == Zone::Grid) {
            page = selected / Grid::PageSize(Shape());
        }
        page = std::clamp(page, 0, std::max(0, PageCount() - 1));
        update();
    }
    // Escape belongs to the open banner or panel, not to leaving full screen. So does the repeat of
    // an Escape held after it closed one.
    if (IsEscape(event) &&
        (HasOverlay() || editing || static_cast<QKeyEvent*>(event)->isAutoRepeat())) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void Home::keyPressEvent(QKeyEvent* event) {
    // Whatever the key moved or started (rearranging, a pick-up) is named once it has.
    const auto announce = qScopeGuard([this] { Announce(); });
    if (IsActivation(event) && Quieted()) {
        event->accept();
        return;
    }
    const auto shape = Shape();
    const int count = static_cast<int>(tiles.size());
    const int page_size = Grid::PageSize(shape);

    if (event->key() == Qt::Key_P && !event->isAutoRepeat() && !editing) {
        // A random antic or TV effect, at will.
        StartAntic(effect_clock.elapsed(), true);
        event->accept();
        return;
    }

    if (editing) {
        // Rearranging: the d-pad moves the carried tile (or the focus), A picks up and puts
        // down, B or Escape finishes.
        if (event->isAutoRepeat() && IsActivation(event)) {
            event->accept();
            return;
        }
        int to = selected;
        switch (event->key()) {
        case Qt::Key_Left:
            to = selected - 1;
            break;
        case Qt::Key_Right:
            to = selected + 1;
            break;
        case Qt::Key_Up:
            to = selected - shape.columns;
            break;
        case Qt::Key_Down:
            to = selected + shape.columns;
            break;
        case Qt::Key_Return:
        case Qt::Key_Enter:
        case Qt::Key_Space:
            if (selected == 0) {
                Sounds::Hover(); // The first tile stays first.
            } else if (!carrying && selected / Grid::PageSize(shape) != page) {
                // Only a tile on the page shown is picked up: not one an empty page left
                // selected behind it.
                Sounds::Hover();
            } else {
                carrying = !carrying;
                mouse_dragging = false;
                Sounds::Click();
                if (!carrying) {
                    SaveOrder();
                }
            }
            update();
            event->accept();
            return;
        case Qt::Key_Escape:
        case Qt::Key_Backspace:
            StopEditing();
            event->accept();
            return;
        default:
            QWidget::keyPressEvent(event);
            return;
        }
        if (count > 0) {
            if (carrying) {
                MoveCarried(to); // Kept off the first place there.
            } else {
                Select(std::clamp(to, 0, count - 1));
                NoteFocus();
            }
        }
        event->accept();
        return;
    }

    // Player 1's A, made by the controller navigation (neither typed nor sent by the pointer
    // layer for a pad), acts on what player 1's pointer is on while it shows, whatever another
    // player's pointer made the focus: on a tile it waits for hold or release, and anything
    // else is clicked as player 1's pointer would click it.
    const int key_player = pointer_hooks.key_player ? pointer_hooks.key_player() : -1;
    if (IsActivation(event) && !event->spontaneous() && key_player < 0 &&
        pointer_hooks.player_one_at) {
        if (const std::optional<QPoint> where = pointer_hooks.player_one_at()) {
            if (!event->isAutoRepeat()) {
                const int tile = TileAt(Canvas::Map(this, QPointF(mapFromGlobal(*where))));
                if (tile >= 0) {
                    if (!IsGone(tile)) {
                        Select(tile);
                        StartHold(tile, HoldSource::Pad);
                    }
                } else if (pointer_hooks.player_one_click) {
                    pointer_hooks.player_one_click();
                }
            }
            event->accept();
            return;
        }
    }

    // A press on a tile waits to see whether it is held (rearranging) or let go (open it).
    if (IsActivation(event) && zone == Zone::Grid) {
        if (event->isAutoRepeat()) {
            event->accept();
            return;
        }
        if (selected >= 0 && selected < count && selected / page_size == page &&
            !IsGone(selected)) {
            if (key_player >= 0) {
                // Sent by the pointer layer for a pad whose pointer is hidden (another player,
                // or a pad read directly). Its release can't be watched here, so it opens the
                // tile at once; rearranging stays with player 1, the mouse and the keyboard.
                Activate();
                event->accept();
                return;
            }
            // Keys the controller sends are made here, not by the system.
            StartHold(selected, event->spontaneous() ? HoldSource::Key : HoldSource::Pad);
            event->accept();
            return;
        }
    }
    // A hold is always player 1's: keys the pointer layer sends for other players (their B, L
    // and R, a directly read pad's d-pad) leave it alone. Player 1's own keys let it go.
    if (hold_source != HoldSource::None && key_player <= 0) {
        CancelHold();
    }
    const int slot = selected % page_size;
    const int row = slot / shape.columns;
    // The tile to land on when the focus comes back into the grid; -1 when the page is empty.
    const auto enter = [&](int wanted_slot) {
        if (selected / page_size == page && selected < count) {
            return selected;
        }
        return Grid::EnterPage(page, wanted_slot, count, shape);
    };
    const auto enter_or = [&](int wanted_slot, Zone fallback) {
        if (const int index = Grid::EnterPage(page, wanted_slot, count, shape); index >= 0) {
            Select(index);
        } else {
            SetZone(fallback);
        }
    };
    // The bar button under a horizontal position, for moving down from the grid.
    const auto nearest_button = [&](qreal x) {
        int best = 0;
        qreal best_distance = 1e9;
        for (int i = 0; i < static_cast<int>(BarButton::Count); ++i) {
            const qreal d = std::abs(BarButtonRect(i).center().x() - x);
            if (d < best_distance) {
                best_distance = d;
                best = i;
            }
        }
        return best;
    };
    const auto leave_grid = [&](Grid::Exit exit) {
        switch (exit) {
        case Grid::Exit::None:
            break;
        case Grid::Exit::LeftArrow:
            SetZone(Zone::LeftArrow);
            break;
        case Grid::Exit::RightArrow:
            SetZone(Zone::RightArrow);
            break;
        case Grid::Exit::Top:
            // Up from the left half reaches the user button, from the right half Discord.
            top_selected = selected / page_size == page &&
                                   TileRect(slot).center().x() < Canvas::Width(this) / 2.0
                               ? 0
                               : 1;
            SetZone(Zone::Top);
            break;
        case Grid::Exit::Bar:
            bar_selected = nearest_button(
                selected / page_size == page ? TileRect(slot).center().x() : Canvas::Width(this) / 2.0);
            SetZone(Zone::Bar);
            break;
        }
    };

    switch (event->key()) {
    case Qt::Key_Left:
    case Qt::Key_Right:
    case Qt::Key_Up:
    case Qt::Key_Down: {
        const Grid::Move move = event->key() == Qt::Key_Left    ? Grid::Move::Left
                                : event->key() == Qt::Key_Right ? Grid::Move::Right
                                : event->key() == Qt::Key_Up    ? Grid::Move::Up
                                                                : Grid::Move::Down;
        switch (zone) {
        case Zone::Grid: {
            if (count == 0 || selected / page_size != page) {
                leave_grid(Grid::Step(0, 0, shape, move).exit);
                break;
            }
            const auto cursor = Grid::Step(selected, count, shape, move);
            if (cursor.exit == Grid::Exit::None) {
                Select(cursor.index);
            } else {
                leave_grid(cursor.exit);
            }
            break;
        }
        case Zone::LeftArrow:
            if (move == Grid::Move::Left) {
                PageBy(-1);
            } else if (move == Grid::Move::Right) {
                enter_or(row * shape.columns, Zone::RightArrow);
            } else if (move == Grid::Move::Up) {
                top_selected = 0;
                SetZone(Zone::Top);
            } else {
                bar_selected = 0;
                SetZone(Zone::Bar);
            }
            break;
        case Zone::RightArrow:
            if (move == Grid::Move::Right) {
                PageBy(1);
            } else if (move == Grid::Move::Left) {
                enter_or(row * shape.columns + shape.columns - 1, Zone::LeftArrow);
            } else if (move == Grid::Move::Up) {
                top_selected = 1;
                SetZone(Zone::Top);
            } else {
                bar_selected = static_cast<int>(BarButton::Count) - 1;
                SetZone(Zone::Bar);
            }
            break;
        case Zone::Top:
            if (move == Grid::Move::Left || move == Grid::Move::Right) {
                top_selected = move == Grid::Move::Left ? 0 : 1;
                update();
            } else if (move == Grid::Move::Down) {
                const bool user = top_selected == 0;
                if (const int index = enter(user ? 0 : shape.columns - 1); index >= 0) {
                    Select(index);
                } else {
                    SetZone(user ? Zone::LeftArrow : Zone::RightArrow);
                }
            }
            break;
        case Zone::Bar:
            if (move == Grid::Move::Left) {
                bar_selected = std::max(0, bar_selected - 1);
                update();
            } else if (move == Grid::Move::Right) {
                bar_selected = std::min(static_cast<int>(BarButton::Count) - 1, bar_selected + 1);
                update();
            } else if (move == Grid::Move::Up) {
                const int last_row = (shape.rows - 1) * shape.columns;
                if (const int index = enter(last_row); index >= 0) {
                    Select(index);
                } else {
                    SetZone(bar_selected < static_cast<int>(BarButton::Count) / 2
                                ? Zone::LeftArrow
                                : Zone::RightArrow);
                }
            }
            break;
        }
        break;
    }
    case Qt::Key_PageUp:
        PageBy(-1);
        break;
    case Qt::Key_PageDown:
        PageBy(1);
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        // One press, one action: a held key's repeat would open Settings again each time the
        // repeat closed it, say.
        if (!event->isAutoRepeat()) {
            Activate();
        }
        break;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    NoteFocus();
    event->accept();
}

void Home::leaveEvent(QEvent*) {
    setCursor(Qt::ArrowCursor);
}

void Home::mouseMoveEvent(QMouseEvent* event) {
    const auto announce = qScopeGuard([this] { Announce(); });
    // The real mouse is player 1; the pointer layer marks its own events with the player.
    const int player = event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    // A dragged tile follows only the pointer that picked it up.
    if (editing && mouse_dragging && player != mouse_player) {
        return;
    }
    focus_player = player;
    const QPoint pos = Canvas::Map(this, event->position());
    if (hold_source == HoldSource::Mouse && player == mouse_player &&
        QLineF(press_pos, QPointF(pos)).length() > 14) {
        // Moved away before it counted as a hold.
        CancelHold();
    }
    if (editing && mouse_dragging) {
        // The carried tile follows the mouse and takes the place it is over; over an arrow it
        // turns the page now and then.
        drag_pos = pos;
        const qint64 now = effect_clock.elapsed();
        if (const int over = TileAt(pos); over >= 1 && over != selected) {
            MoveCarried(over);
        } else if (now - drag_page_turn > 800 &&
                   (ArrowRect(true).adjusted(-20, -60, 20, 60).contains(pos) ||
                    ArrowRect(false).adjusted(-20, -60, 20, 60).contains(pos))) {
            drag_page_turn = now;
            const bool left = ArrowRect(true).adjusted(-20, -60, 20, 60).contains(pos);
            const int page_size = Grid::PageSize(Shape());
            const int target = left ? page * page_size - 1 : (page + 1) * page_size;
            if (target >= 1 && target < tiles.size()) {
                MoveCarried(target);
            }
        }
        update();
        return;
    }
    bool over = true;
    if (const int tile = TileAt(pos); tile >= 0) {
        // While the pad carries a tile, the d-pad moves `selected`: hovering must not change it.
        if (!carrying) {
            Select(tile);
        }
    } else if (const int button = BarButtonAt(pos); button >= 0) {
        bar_selected = button;
        SetZone(Zone::Bar);
        update();
    } else if (ArrowRect(true).contains(pos)) {
        SetZone(Zone::LeftArrow);
    } else if (ArrowRect(false).contains(pos)) {
        SetZone(Zone::RightArrow);
    } else if (DiscordRect().contains(pos)) {
        top_selected = 1;
        SetZone(Zone::Top);
    } else if (UserRect().united(UserNameRect()).contains(pos)) {
        top_selected = 0;
        SetZone(Zone::Top);
    } else {
        over = false;
    }
    // Player 1 moving the focus off a tile held with the pad or a key lets it go unopened;
    // another player's pointer only moves the shared focus.
    if ((hold_source == HoldSource::Pad || hold_source == HoldSource::Key) && focus_player == 0 &&
        (zone != Zone::Grid || selected != hold_tile)) {
        CancelHold();
    }
    // The logo shakes when the pointer comes onto it.
    const bool on_logo = LogoRect().adjusted(-8, -8, 8, 8).contains(pos);
    if (on_logo && !logo_hovered) {
        PokeLogo(false);
    }
    logo_hovered = on_logo;
    over = over || on_logo;
    setCursor(over ? Qt::PointingHandCursor : Qt::ArrowCursor);
    NoteFocus();
    update();
}

void Home::mousePressEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton || Quieted()) {
        return;
    }
    const QPoint pos = Canvas::Map(this, event->position());
    const int player = event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    // While one pointer drags a tile, another's press neither takes it nor ends rearranging.
    if (editing && mouse_dragging && player != mouse_player) {
        return;
    }
    const auto settle = qScopeGuard([this] { last_focus_key = FocusKey(); });
    if (editing) {
        // A tile is picked up and dragged; anywhere else finishes rearranging.
        const int tile = TileAt(pos);
        if (tile >= 1 && !IsGone(tile)) {
            Select(tile);
            carrying = true;
            mouse_dragging = true;
            mouse_player = player;
            drag_pos = pos;
            Sounds::Click();
            update();
        } else if (tile != 0) {
            StopEditing();
        }
        return;
    }
    if (LogoRect().adjusted(-8, -8, 8, 8).contains(pos)) {
        PokeLogo(true);
        return;
    }
    if (const int tile = TileAt(pos); tile >= 0) {
        if (IsGone(tile)) {
            return;
        }
        // Opened when let go; held, it starts rearranging.
        Select(tile);
        press_pos = pos;
        mouse_player = player;
        StartHold(tile, HoldSource::Mouse);
    } else if (const int button = BarButtonAt(pos); button >= 0) {
        Sounds::Click();
        bar_selected = button;
        SetZone(Zone::Bar);
        ActivateBar(button);
    } else if (ArrowRect(true).adjusted(-20, -60, 20, 60).contains(pos)) {
        Sounds::Click();
        PageBy(-1);
    } else if (ArrowRect(false).adjusted(-20, -60, 20, 60).contains(pos)) {
        Sounds::Click();
        PageBy(1);
    } else if (DiscordRect().contains(pos)) {
        Sounds::Click();
        emit DiscordRequested();
    } else if (UserRect().united(UserNameRect()).contains(pos)) {
        Sounds::Click();
        top_selected = 0;
        SetZone(Zone::Top);
        ShowUsers();
    }
}

void Home::mouseReleaseEvent(QMouseEvent* event) {
    if (event->button() != Qt::LeftButton) {
        return;
    }
    // Only the release of the press that made the hold or drag ends it.
    const int player = event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    if (player != mouse_player) {
        return;
    }
    if (hold_source == HoldSource::Mouse) {
        HoldReleased();
        return;
    }
    if (editing && mouse_dragging) {
        // Put down where it is.
        mouse_dragging = false;
        carrying = false;
        Sounds::Click();
        SaveOrder();
        update();
        Announce();
    }
}

void Home::keyReleaseEvent(QKeyEvent* event) {
    if (IsActivation(event) && !event->isAutoRepeat() && hold_source == HoldSource::Key) {
        HoldReleased();
        event->accept();
        return;
    }
    QWidget::keyReleaseEvent(event);
}

void Home::StartHold(int tile, HoldSource source) {
    hold_tile = tile;
    hold_path = tile >= 0 && tile < tiles.size() ? tiles[tile].path : QString{};
    hold_source = source;
    hold_timer.start();
    if (source == HoldSource::Pad) {
        hold_poll.start();
    }
}

void Home::CancelHold() {
    hold_timer.stop();
    hold_poll.stop();
    hold_tile = -1;
    hold_path.clear();
    hold_source = HoldSource::None;
}

bool Home::HeldTileStill(int tile, const QString& path) const {
    return tile >= 0 && tile < tiles.size() && tiles[tile].path == path &&
           tile / Grid::PageSize(Shape()) == page && !IsGone(tile) && !HasOverlay() &&
           QApplication::activeModalWidget() == nullptr;
}

void Home::HoldReleased() {
    const int tile = hold_tile;
    const QString path = hold_path;
    CancelHold();
    if (HeldTileStill(tile, path)) {
        Select(tile);
        Activate();
        last_focus_key = FocusKey();
    }
}

bool Home::PadEnterHeld() const {
    // Player 1's Enter as the controller navigation reads it: from a connected record only (a
    // pad left mapped to a released record may be another player's now), with the button it
    // maps to Enter for the controller's type (X on a right Joy-Con, DDown on a left one), and
    // not through a binding of a controller another player owns.
    const auto& players = Settings::values.players.GetValue();
    const auto* one = hid_core.GetEmulatedController(Core::HID::NpadIdType::Player1);
    const auto* handheld = hid_core.GetEmulatedController(Core::HID::NpadIdType::Handheld);
    if (one == nullptr || handheld == nullptr) {
        return false;
    }
    // Player 1 playing on the handheld presses as the handheld does.
    const bool reads_one = players[0].connected;
    const bool reads_handheld = players[Players::HandheldIndex].connected;
    const auto button = ControllerNavigation::EnterButton(
        (reads_one || !reads_handheld ? one : handheld)->GetNpadStyleIndex());
    if (button >= Settings::NativeButton::NumButtons) {
        return false;
    }
    const auto held = [&](const Core::HID::EmulatedController& controller, std::size_t record) {
        return players[record].connected && controller.GetButtonsValues()[button].value &&
               !Players::ReadsOthersPad(players, 0, players[record].buttons[button],
                                        Settings::NativeButton::A);
    };
    return held(*one, 0) || held(*handheld, Players::HandheldIndex);
}

void Home::StartEditing() {
    if (editing) {
        return;
    }
    editing = true;
    carrying = false;
    mouse_dragging = false;
    // Effects and antics on the tiles stop while they are being moved.
    effects.clear();
    if (antic.kind == Antic::Kind::Walk || antic.kind == Antic::Kind::Hinge) {
        antic = {};
    }
    Sounds::Click();
    zone = Zone::Grid;
    update();
}

void Home::StopEditing() {
    if (!editing) {
        return;
    }
    if (carrying) {
        SaveOrder();
    }
    editing = false;
    carrying = false;
    mouse_dragging = false;
    Sounds::Click();
    update();
    Announce(); // Hiding the home ends rearranging too.
}

void Home::MoveCarried(int to) {
    const int count = static_cast<int>(tiles.size());
    if (count < 2) {
        return;
    }
    to = std::clamp(to, 1, count - 1);
    if (to == selected || selected < 1) {
        return;
    }
    tiles.move(selected, to);
    // Moves the focus (and the page) along with it.
    const int from = selected;
    selected = -1;
    Select(to);
    if (from != to) {
        Sounds::Hover();
    }
    // Saved as it goes, so a refresh of the list keeps the new place.
    SaveOrder();
    update();
}

void Home::SaveOrder() {
    // Arranging by hand turns off ordering by last played (the first tile still follows it).
    const bool was_auto = UISettings::values.channel_auto_order.GetValue();
    UISettings::values.channel_auto_order = false;
    QStringList order;
    order.reserve(tiles.size());
    for (const auto& tile : tiles) {
        // A suspended game's own tile goes with the game: the library doesn't list it.
        if (tile.outside_library) {
            continue;
        }
        order.push_back(IsBlank(tile) ? QString(BlankPrefix) : PathKey(tile.path));
    }
    while (!order.isEmpty() && order.back() == BlankPrefix) {
        order.removeLast();
    }
    Art::SetCustomOrder(order);
    if (was_auto) {
        emit OrderChanged();
    }
}

bool Home::IsGone(int index) const {
    if (index < 0 || index >= tiles.size()) {
        return false;
    }
    const QString& path = tiles[index].path;
    return path == missing_path ||
           ((antic.kind == Antic::Kind::Walk || antic.kind == Antic::Kind::Hinge) &&
            antic.path == path);
}

void Home::PokeLogo(bool click) {
    const qint64 now = effect_clock.elapsed();
    if (antic.kind == Antic::Kind::LogoFall) {
        return; // It is already falling.
    }
    if (click) {
        logo_clicks = now - last_logo_click < 1200 ? logo_clicks + 1 : 1;
        last_logo_click = now;
        Sounds::Click();
        if (logo_clicks >= 3) {
            // Third click: it falls like an apple and floats back.
            logo_clicks = 0;
            antic = {};
            antic.kind = Antic::Kind::LogoFall;
            antic.start = now;
            effect_timer.setInterval(Theme::FrameMs());
            update();
            return;
        }
    }
    logo_shake_start = now;
    effect_timer.setInterval(Theme::FrameMs());
    update();
}

void Home::PadBlanks() {
    const QString keep = selected >= 0 && selected < tiles.size() ? tiles[selected].path : QString{};
    while (!tiles.isEmpty() && IsBlank(tiles.back())) {
        tiles.removeLast();
    }
    if (tiles.isEmpty()) {
        return; // No games: the page says how to add some.
    }
    const int page_size = Grid::PageSize(Shape());
    while (tiles.size() % page_size != 0) {
        Tile blank;
        blank.path = QString(BlankPrefix);
        tiles.append(blank);
    }
    // Numbered, so each has its own effects and can be the one that walks off.
    int number = 0;
    for (auto& tile : tiles) {
        if (IsBlank(tile)) {
            tile.path = QStringLiteral("%1%2").arg(BlankPrefix).arg(number++);
        }
    }
    if (!keep.isEmpty()) {
        for (int i = 0; i < tiles.size(); ++i) {
            if (tiles[i].path == keep) {
                selected = i;
                break;
            }
        }
    }
    selected = std::clamp(selected, 0, static_cast<int>(tiles.size()) - 1);
}

void Home::PageChanged() {
    // A tile that walked or fell off is back when its page shows again.
    const int page_size = Grid::PageSize(Shape());
    for (const QString* path : {&missing_path, &antic.path}) {
        if (path->isEmpty()) {
            continue;
        }
        int index = -1;
        for (int i = 0; i < tiles.size(); ++i) {
            if (tiles[i].path == *path) {
                index = i;
                break;
            }
        }
        if (index < 0 || index / page_size != page) {
            if (path == &antic.path) {
                if (antic.kind == Antic::Kind::Walk || antic.kind == Antic::Kind::Hinge) {
                    antic = {};
                }
            } else {
                missing_path.clear();
            }
        }
    }
}

namespace {
// Only one tile goes missing per start of Lichii.
bool missing_used = false;

constexpr qint64 AnticLength(int kind) {
    return kind == 3 ? 3300 : 3400; // Hinge; the logo fall and the walk.
}

qreal SmoothStep(qreal x) {
    x = std::clamp(x, 0.0, 1.0);
    return x * x * (3 - 2 * x);
}

// Player 1's auto bindings and kept keys as saved in the config: one line each, in URL-safe
// Base64, as the config file keeps a value on one line.
constexpr auto SavedLinesEncoding = QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals;

std::string JoinLines(const std::vector<std::string>& lines) {
    std::string out;
    for (const auto& line : lines) {
        out += line;
        out += '\n';
    }
    return QByteArray::fromStdString(out).toBase64(SavedLinesEncoding).toStdString();
}

// None when the text isn't what JoinLines wrote.
std::vector<std::string> SplitLines(const std::string& text) {
    const auto decoded = QByteArray::fromBase64Encoding(
        QByteArray::fromStdString(text),
        SavedLinesEncoding | QByteArray::AbortOnBase64DecodingErrors);
    if (!decoded) {
        return {};
    }
    const std::string plain = decoded.decoded.toStdString();
    std::vector<std::string> lines;
    std::size_t start = 0;
    for (std::size_t end = plain.find('\n'); end != std::string::npos;
         end = plain.find('\n', start)) {
        lines.push_back(plain.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

// The controller type, then every button, stick and motion binding.
std::string SaveKeys(const std::optional<Settings::PlayerInput>& keys) {
    if (!keys) {
        return {};
    }
    std::vector<std::string> lines;
    lines.push_back(std::to_string(static_cast<int>(keys->controller_type)));
    lines.insert(lines.end(), keys->buttons.begin(), keys->buttons.end());
    lines.insert(lines.end(), keys->analogs.begin(), keys->analogs.end());
    lines.insert(lines.end(), keys->motions.begin(), keys->motions.end());
    return JoinLines(lines);
}

// The keys SaveKeys wrote, over player 1's other settings; none when they don't fit this
// version's bindings.
std::optional<Settings::PlayerInput> LoadKeys(const std::string& text,
                                              const Settings::PlayerInput& player) {
    const auto lines = SplitLines(text);
    Settings::PlayerInput keys = player;
    if (lines.size() != 1 + keys.buttons.size() + keys.analogs.size() + keys.motions.size()) {
        return std::nullopt;
    }
    int type = -1;
    const char* const type_end = lines[0].data() + lines[0].size();
    if (std::from_chars(lines[0].data(), type_end, type).ptr != type_end ||
        type < static_cast<int>(Settings::ControllerType::ProController) ||
        type > static_cast<int>(Settings::ControllerType::SegaGenesis)) {
        return std::nullopt;
    }
    keys.controller_type = static_cast<Settings::ControllerType>(type);
    auto line = lines.begin() + 1;
    for (auto& binding : keys.buttons) {
        binding = *line++;
    }
    for (auto& binding : keys.analogs) {
        binding = *line++;
    }
    for (auto& binding : keys.motions) {
        binding = *line++;
    }
    return keys;
}
} // namespace

void Home::StartTileAntic(Antic::Kind kind, qint64 now) {
    // A tile on the page other than the focused (and the first, which is the game in play).
    const int page_size = Grid::PageSize(Shape());
    QList<int> choices;
    for (int slot = 0; slot < page_size; ++slot) {
        const int index = page * page_size + slot;
        if (index < tiles.size() && index != 0 && !(zone == Zone::Grid && index == selected) &&
            tiles[index].path != missing_path) {
            choices.push_back(index);
        }
    }
    if (choices.isEmpty()) {
        return;
    }
    const int index = choices[QRandomGenerator::global()->bounded(static_cast<int>(choices.size()))];
    antic.kind = kind;
    antic.start = now;
    antic.path = tiles[index].path;
    // Walks off to the nearer side; hinges on a random top corner.
    const qreal centre = TileRect(index % page_size).center().x();
    antic.side = kind == Antic::Kind::Walk
                     ? (centre < Canvas::Width(this) / 2 ? -1 : 1)
                     : (QRandomGenerator::global()->bounded(2) == 0 ? -1 : 1);
    missing_used = true;
    effects.remove(antic.path);
}

void Home::StartAntic(qint64 now, bool at_will) {
    if (antic.kind != Antic::Kind::None || editing || HasOverlay() || !isVisible()) {
        return;
    }
    auto* random = QRandomGenerator::global();
    // The choices: the logo falls, a tile walks off, a tile falls off its hinge, or a TV effect.
    // A tile that goes missing comes back when its page is left, so only with another page.
    const bool can_go_missing = !missing_used && PageCount() > 1;
    QList<int> kinds{0, 3};
    if (can_go_missing) {
        kinds << 1 << 2;
    }
    int pick;
    if (at_will) {
        pick = kinds[random->bounded(static_cast<int>(kinds.size()))];
    } else {
        const int roll = random->bounded(100);
        pick = roll < 14 ? 0 : (can_go_missing && roll < 22) ? (roll < 18 ? 1 : 2) : 3;
    }
    switch (pick) {
    case 0:
        antic.kind = Antic::Kind::LogoFall;
        antic.start = now;
        antic.path.clear();
        break;
    case 1:
        StartTileAntic(Antic::Kind::Walk, now);
        break;
    case 2:
        StartTileAntic(Antic::Kind::Hinge, now);
        break;
    default: {
        const int page_size = Grid::PageSize(Shape());
        QStringList keys;
        for (int slot = 0; slot < page_size; ++slot) {
            const int index = page * page_size + slot;
            if (index < tiles.size()) {
                if (!(zone == Zone::Grid && index == selected) &&
                    tiles[index].path != missing_path) {
                    keys.push_back(tiles[index].path);
                }
            } else {
                keys.push_back(QStringLiteral("#slot%1").arg(slot));
            }
        }
        if (!keys.isEmpty()) {
            StartEffect(keys[random->bounded(static_cast<int>(keys.size()))], now);
        }
        break;
    }
    }
    effect_timer.setInterval(Theme::FrameMs());
    update();
}

void Home::AnticTransform(const QRectF& r, qint64 now, QTransform& transform, qreal& legs,
                          qreal& stride) const {
    const qreal u = static_cast<qreal>(now - antic.start);
    if (antic.kind == Antic::Kind::Walk) {
        // Legs grow, then it strolls off the side of the screen, bobbing with each step.
        legs = 46 * SmoothStep(u / 600);
        qreal dx = 0;
        if (u > 600) {
            const qreal v = std::clamp((u - 600) / 2800, 0.0, 1.0);
            const qreal distance = antic.side > 0 ? Canvas::Width(this) - r.left() + 80
                                                  : r.right() + 80;
            dx = antic.side * distance * v;
            stride = (u - 600) * 0.016;
        }
        const qreal bob = -std::abs(std::sin(stride)) * 8;
        transform.translate(dx, -legs * 0.85 + bob);
    } else if (antic.kind == Antic::Kind::Hinge) {
        // Rattles loose, swings down from one top corner, then drops off the bottom.
        const QPointF pivot = antic.side > 0 ? r.topRight() : r.topLeft();
        const qreal sign = antic.side > 0 ? -1.0 : 1.0;
        qreal angle = 0;
        qreal fall = 0;
        constexpr qreal Hang = 80;
        if (u < 700) {
            angle = 3.0 * std::sin(u * 0.09) * (u / 700);
        } else if (u < 2300) {
            const qreal v = (u - 700) / 1600;
            angle = Hang * (1 - std::exp(-4 * v) * std::cos(9 * v));
        } else {
            const qreal w = std::clamp((u - 2300) / 1000, 0.0, 1.0);
            angle = Hang * (1 - std::exp(-4.0) * std::cos(9.0)) + 50 * w;
            fall = (Canvas::Height(this) - r.top() + r.height() * 1.5) * w * w;
        }
        transform.translate(pivot.x(), pivot.y() + fall);
        transform.rotate(sign * angle);
        transform.translate(-pivot.x(), -pivot.y());
    }
}

void Home::wheelEvent(QWheelEvent* event) {
    const int delta = event->angleDelta().y() != 0 ? event->angleDelta().y()
                                                   : event->angleDelta().x();
    // While a tile is carried the focus is the tile: paging would put it somewhere else.
    if (std::abs(delta) >= 60 && !carrying) {
        PageBy(delta > 0 ? -1 : 1);
        NoteFocus();
    }
    event->accept();
}

void Home::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    for (QWidget* overlay : {static_cast<QWidget*>(banner.data()),
                             static_cast<QWidget*>(controllers.data()),
                             static_cast<QWidget*>(users.data()),
                             static_cast<QWidget*>(multiplayer.data())}) {
        if (overlay != nullptr) {
            overlay->setGeometry(rect());
        }
    }
    PadBlanks();
    // The page follows the focused tile when the number of tiles per page changes, and always a
    // carried one, wherever the focus is.
    if (!tiles.isEmpty() && (zone == Zone::Grid || carrying)) {
        page = selected / Grid::PageSize(Shape());
    }
    page = std::clamp(page, 0, PageCount() - 1);
    UpdateWindowChrome();
}

void Home::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    Art::Player::Instance().SetActive(false);
    music_timer.stop();
    // Nothing to animate or watch while hidden; showEvent starts them again.
    effect_timer.stop();
    clock_timer.stop();
    pad_watch.stop();
    Music::SetGame(0);
    Music::SetHome(false);
    CancelHold();
    StopEditing();
}

void Home::PlayChosenMusic() {
    if (!isVisible() || game_in_front) {
        return;
    }
    if (banner) {
        return; // The banner set its game when it opened.
    }
    const bool on_tile = zone == Zone::Grid && selected >= 0 && selected < tiles.size();
    Music::SetGame(on_tile ? tiles[selected].program_id : 0);
}

void Home::CheckPlayerOne() {
    if (input_subsystem == nullptr || !isVisible() || controllers || !controllers_editable ||
        (input_allowed && !input_allowed()) || QApplication::activeModalWidget() != nullptr) {
        // Never while a game is open (in front or suspended), as on the Controllers page; that
        // page lets controllers join itself. Nor under a dialog (Settings' controls may have
        // edits not yet applied): the device list is looked at again once it closes.
        return;
    }
    std::vector<Common::ParamPackage> pads;
    std::vector<std::string> keys;
    for (const auto& device : input_subsystem->GetInputDevices()) {
        const std::string engine = device.Get("engine", "");
        if ((engine == "sdl" || engine == "joycon") && device.Has("guid")) {
            pads.push_back(device);
            keys.push_back(engine + '|' + device.Get("guid", "") + '|' +
                           std::to_string(device.Get("port", 0)));
        }
    }
    const bool changed = keys != pad_keys;
    pad_keys = std::move(keys);
    // The first check that gets this far looks once, wherever it came from (a show, or the timer
    // once a game closed or a dialog went away); after that only a changed device list does, so
    // a controller plugged in while Home was hidden is still noticed.
    const bool first = !player_one_checked;
    player_one_checked = true;
    if (!first && !changed) {
        return;
    }

    auto& players = Settings::values.players.GetValue();
    if (first) {
        // What an earlier run of Lichii left: its own bindings and the keys a pad stood in for.
        auto_bindings = SplitLines(UISettings::values.channel_auto_bindings.GetValue());
        keys_before_pad =
            LoadKeys(UISettings::values.channel_keys_before_pad.GetValue(), players[0]);
    }
    // Saved with the config whatever this check decides, so a restart picks up where it left;
    // before ControllersChanged too, which saves the config.
    const auto remember = [this] {
        UISettings::values.channel_auto_bindings = JoinLines(auto_bindings);
        UISettings::values.channel_keys_before_pad = SaveKeys(keys_before_pad);
    };
    const auto save = qScopeGuard(remember);
    const auto uses = [](const Settings::PlayerInput& player, const Common::ParamPackage& pad) {
        const Common::ParamPackage a(player.buttons[Settings::NativeButton::A]);
        return a.Get("engine", "") == pad.Get("engine", "") &&
               a.Get("guid", "") == pad.Get("guid", "") && a.Get("port", 0) == pad.Get("port", 0);
    };
    // Any binding counts: the other Joy-Con of a pair, or motion read from a second controller.
    const auto used = [&players](const Common::ParamPackage& pad) {
        const std::string guid = pad.Get("guid", "");
        const std::string guid2 = pad.Get("guid2", "");
        const std::string port = std::to_string(pad.Get("port", 0));
        return std::any_of(players.begin(), players.end(), [&](const auto& player) {
            return player.connected && Players::UsesController(player, guid, guid2, port);
        });
    };
    // The drivers list a Joy-Con pair (with the second Joy-Con as guid2) besides each Joy-Con: a
    // free pair is taken whole.
    const auto in_free_pair = [&](const Common::ParamPackage& pad) {
        return !pad.Has("guid2") && std::any_of(pads.begin(), pads.end(), [&](const auto& pair) {
                   return pair.Has("guid2") && pair.Get("port", 0) == pad.Get("port", 0) &&
                          (pair.Get("guid", "") == pad.Get("guid", "") ||
                           pair.Get("guid2", "") == pad.Get("guid", "")) &&
                          !used(pair);
               });
    };
    const Common::ParamPackage* free_pad = nullptr;
    for (const auto& pad : pads) {
        if (!used(pad) && !in_free_pair(pad)) {
            free_pad = &pad;
            break;
        }
    }
    // Player 1 playing on the handheld (set in Settings > Controls) has its controller there.
    if (players[Players::HandheldIndex].connected && !players[0].connected) {
        return;
    }
    const auto& one = players[0];
    const std::string engine = Common::ParamPackage(one.buttons[Settings::NativeButton::A])
                                   .Get("engine", "");
    const bool on_pad = engine == "sdl" || engine == "joycon";
    const bool pad_missing =
        on_pad && std::none_of(pads.begin(), pads.end(),
                               [&](const auto& pad) { return uses(one, pad); });
    // Compared by value: Settings may save an unchanged binding in another form ("" as
    // "[empty]", its parameters in another order).
    const auto bindings = [](const Settings::PlayerInput& player) {
        std::vector<std::string> all;
        all.reserve(player.buttons.size() + player.analogs.size() + player.motions.size());
        for (const auto& binding : player.buttons) {
            all.push_back(Players::CanonicalBinding(binding));
        }
        for (const auto& binding : player.analogs) {
            all.push_back(Players::CanonicalBinding(binding));
        }
        for (const auto& binding : player.motions) {
            all.push_back(Players::CanonicalBinding(binding));
        }
        return all;
    };
    // A controller Lichii chose itself, with its bindings as Lichii set them: replacing it
    // loses nothing the player made.
    const bool own_choice = !auto_bindings.empty() && bindings(one) == auto_bindings;
    // Player 1 without a controller: none at all, the keyboard, or a controller that isn't
    // plugged in, when Lichii chose it, or when Lichii starts with no choice of its own on record.
    // A mapping without A that binds something else is the player's own and stays, as does one
    // the player changed since Lichii last set it.
    const bool unbound = engine.empty() && !Players::HasBindings(one);
    const bool empty = !one.connected || unbound ||
                       (pad_missing && ((first && auto_bindings.empty()) || own_choice));
    // A keyboard player 1 takes a free pad only on the keyboard alone: a mapping that reads a
    // controller too (A on a key, a stick on a pad) is the player's own and stays.
    const bool keyboard_only = engine == "keyboard" && !Players::ReadsController(one);
    // The keys kept for a pad Lichii gave a keyboard player 1 last only while it is mapped as
    // Lichii mapped it: changed since, it is the player's own.
    if (!own_choice) {
        keys_before_pad.reset();
    }
    bool assigned = false;
    if (empty || keyboard_only) {
        if (free_pad != nullptr) {
            const Settings::PlayerInput keyboard_mapping = one;
            assigned = ControllersPage::MapPad(0, free_pad->Serialize(), input_subsystem);
            if (assigned && keyboard_only) {
                keys_before_pad = keyboard_mapping;
            }
        } else if (empty && keys_before_pad) {
            // The pad that stood in for a keyboard player 1's keys is gone: their keys come back.
            auto& player = players[0];
            player.buttons = keys_before_pad->buttons;
            player.analogs = keys_before_pad->analogs;
            player.motions = keys_before_pad->motions;
            player.controller_type = keys_before_pad->controller_type;
            player.connected = true;
            keys_before_pad.reset();
            assigned = true;
        } else if (empty) {
            ControllersPage::MapKeyboard(0);
            assigned = true;
        }
    }
    if (assigned) {
        auto_bindings = bindings(players[0]);
        remember();
        ControllersPage::ReleaseHandheld(hid_core);
        if (auto* controller = hid_core.GetEmulatedControllerByIndex(0)) {
            controller->ReloadFromSettings();
        }
        emit ControllersChanged();
        update();
    }
}

void Home::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    effect_timer.start();
    clock_timer.start();
    pad_watch.start();
    CheckPlayerOne();
    // Moving pictures play only when Settings allows them.
    Art::Player::Instance().SetActive(UISettings::values.channel_animated_art.GetValue());
    // The order follows the last played games, which change while the home is hidden.
    ScheduleRebuild();
    UpdateWindowChrome();
    if (!HasOverlay()) {
        setFocus(Qt::OtherFocusReason);
    }
    StartIntro();
    Music::SetHome(!game_in_front);
    if (!game_in_front) {
        music_timer.start();
    }
}

void Home::StartEffect(const QString& key, qint64 now) {
    auto* random = QRandomGenerator::global();
    const bool empty = key.startsWith(QLatin1Char('#'));
    const int roll = random->bounded(100);
    TileEffect effect;
    if (empty) {
        // An empty set crackles with static or switches off and on.
        effect.kind = roll < 55 ? TileEffect::Kind::Static
                      : roll < 85 ? TileEffect::Kind::PowerCycle
                                  : TileEffect::Kind::Roll;
    } else {
        effect.kind = roll < 30   ? TileEffect::Kind::Wobble
                      : roll < 48 ? TileEffect::Kind::Static
                      : roll < 62 ? TileEffect::Kind::Roll
                      : roll < 82 ? TileEffect::Kind::PowerCycle
                                  : TileEffect::Kind::Glitch;
    }
    effect.start = now;
    effect.duration = effect.kind == TileEffect::Kind::PowerCycle ? 1000 + random->bounded(500)
                                                                  : 300 + random->bounded(300);
    effects.insert(key, effect);
}

void Home::TickEffects() {
    constexpr qint64 EffectEvery = 22000;
    const qint64 now = effect_clock.elapsed();
    bool any_active = false;
    for (auto it = effects.begin(); it != effects.end();) {
        if (now >= it->start + it->duration) {
            it = effects.erase(it);
        } else {
            any_active = true;
            ++it;
        }
    }
    // Something besides a TV effect moves, so the whole page repaints.
    bool whole = false;
    if (antic.kind != Antic::Kind::None) {
        whole = true;
        if (now >= antic.start + AnticLength(static_cast<int>(antic.kind))) {
            if (antic.kind == Antic::Kind::Walk || antic.kind == Antic::Kind::Hinge) {
                // Gone until its page is left.
                missing_path = antic.path;
            }
            antic = {};
            update();
        } else {
            any_active = true;
        }
    }
    if (editing || now - logo_shake_start < 600) {
        any_active = true; // The tiles or the logo shake.
        whole = true;
    }
    // Nobody is looking while another window (a game, another program) is in front.
    const bool in_front = isVisible() && window()->isActiveWindow();
    const bool birthday = Theme::Birthday();
    if (birthday && in_front && !HasOverlay()) {
        any_active = true; // The tiles dance.
        whole = true;
    }
    const bool random_effects = UISettings::values.channel_effects.GetValue();
    if (next_effect_at < 0) {
        next_effect_at = now + EffectEvery;
    }
    if (now >= next_effect_at) {
        next_effect_at = now + EffectEvery;
        if (!random_effects) {
            // Settings turned the random effects off.
        } else if (!any_active && in_front && !HasOverlay() &&
            slide.state() != QAbstractAnimation::Running &&
            QRandomGenerator::global()->bounded(100) < 26) {
            // Now and then an antic instead of a TV effect.
            StartAntic(now, false);
            any_active = antic.kind != Antic::Kind::None || !effects.isEmpty();
            whole = whole || antic.kind != Antic::Kind::None;
        } else if (!any_active && in_front && !HasOverlay() &&
            slide.state() != QAbstractAnimation::Running) {
            // One set on the page, picked at random; the focused tile stays still so its art is
            // easy to see.
            const int page_size = Grid::PageSize(Shape());
            const int first = page * page_size;
            QStringList keys;
            for (int slot = 0; slot < page_size; ++slot) {
                const int index = first + slot;
                if (index < tiles.size()) {
                    if (!(zone == Zone::Grid && index == selected)) {
                        keys.push_back(tiles[index].path);
                    }
                } else {
                    keys.push_back(QStringLiteral("#slot%1").arg(slot));
                }
            }
            if (!keys.isEmpty()) {
                StartEffect(keys[QRandomGenerator::global()->bounded(
                                static_cast<int>(keys.size()))],
                            now);
                any_active = true;
            }
        }
    }
    // Repaint smoothly only while something moves; otherwise just look in now and then.
    const int interval = any_active ? Theme::FrameMs() : 250;
    if (effect_timer.interval() != interval) {
        effect_timer.setInterval(interval);
    }
    if (any_active || was_animating) {
        if (whole || was_whole || slide.state() == QAbstractAnimation::Running) {
            update();
            effect_region = {};
        } else {
            // Only TV effects: repaint the tiles they are on (and where they were last frame).
            QRegion region;
            const int page_size = Grid::PageSize(Shape());
            for (int slot = 0; slot < page_size; ++slot) {
                const int index = page * page_size + slot;
                const QString key = index < tiles.size() ? tiles[index].path
                                                         : QStringLiteral("#slot%1").arg(slot);
                if (effects.contains(key)) {
                    region += Canvas::ToReal(this, TileRect(slot).adjusted(-14, -14, 14, 14));
                }
            }
            update(region + effect_region);
            effect_region = region;
        }
    }
    was_animating = any_active;
    was_whole = any_active && whole;
}

void Home::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    Art::PaintBackdrop(p, Canvas::Rect(this));

    const auto shape = Shape();
    const int page_size = Grid::PageSize(shape);
    const int pages = PageCount();
    const qreal offset = SlideOffset();
    const QColor focus_color = FocusColor();
    const qreal margin = std::max(32.0, Canvas::Width(this) * 0.04);
    const qint64 now = effect_clock.elapsed();

    // Header: the current user and the Lichii logo and name on the left; players online and the
    // Discord button on the right.
    {
        const QRectF user = UserRect();
        const bool user_focus = zone == Zone::Top && top_selected == 0 && !HasOverlay();
        if (auto& manager = QtCommon::system->GetProfileManager(); manager.GetUserCount() > 0) {
            const auto index = std::clamp<std::size_t>(
                static_cast<std::size_t>(Settings::values.current_user.GetValue()), 0,
                manager.GetUserCount() - 1);
            if (const auto uuid = manager.GetUser(index)) {
                QImage picture = Users::Avatar(
                    *uuid, static_cast<int>(user.width() * (devicePixelRatioF() * Canvas::Scale(this))));
                picture.setDevicePixelRatio((devicePixelRatioF() * Canvas::Scale(this)));
                QPainterPath circle;
                circle.addEllipse(user);
                p.save();
                p.setRenderHint(QPainter::SmoothPixmapTransform);
                p.setClipPath(circle);
                p.drawImage(user, picture);
                p.restore();
            }
        }
        p.setPen(QPen(user_focus ? focus_color : Theme::GlassEdge(), user_focus ? 3.0 : 1.5));
        p.setBrush(Qt::NoBrush);
        p.drawEllipse(user.adjusted(user_focus ? -3 : 0, user_focus ? -3 : 0,
                                    user_focus ? 3 : 0, user_focus ? 3 : 0));

        if (const int online = online_players.load(); online >= 0 && OnlineRect().width() > 0) {
            const QRectF pill = OnlineRect();
            Theme::PaintGlass(p, pill, pill.height() / 2, Theme::Glass(), Theme::GlassEdge(), 1.5);
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0x3d, 0xd6, 0x8c));
            p.drawEllipse(QPointF(pill.left() + 22, pill.center().y()), 5, 5);
            p.setPen(Theme::InkSoft());
            p.setFont(Theme::Font(14, 650));
            p.drawText(pill.adjusted(36, 0, -10, 0), Qt::AlignLeft | Qt::AlignVCenter,
                       tr("%n online", "", online));
        }

        // The user's name under the picture.
        if (auto& manager = QtCommon::system->GetProfileManager(); manager.GetUserCount() > 0) {
            const auto index = std::clamp<std::size_t>(
                static_cast<std::size_t>(Settings::values.current_user.GetValue()), 0,
                manager.GetUserCount() - 1);
            if (const auto uuid = manager.GetUser(index)) {
                const QRectF name = UserNameRect();
                p.setPen(user_focus ? Theme::Ink() : Theme::InkSoft());
                p.setFont(Theme::Font(14, 650));
                p.drawText(name, Qt::AlignCenter,
                           p.fontMetrics().elidedText(Users::Name(manager, *uuid), Qt::ElideRight,
                                                      static_cast<int>(name.width())));
            }
        }

        const QRectF logo = LogoRect();
        const qreal logo_size = logo.width();
        // While the startup animation runs, its own logo flies into this place; a falling logo
        // is drawn last, over everything.
        if (!intro_page && antic.kind != Antic::Kind::LogoFall) {
            static const QIcon lichii_icon(QStringLiteral(":/img/lichii.ico"));
            p.save();
            if (const qint64 shaken = now - logo_shake_start; shaken >= 0 && shaken < 600) {
                // A quick wobble that dies away.
                const qreal fade = 1.0 - shaken / 600.0;
                p.translate(logo.center());
                p.rotate(14 * std::sin(shaken * 0.045) * fade);
                p.translate(-logo.center());
            }
            p.drawPixmap(logo.toRect(),
                         lichii_icon.pixmap(QSize(int(logo_size), int(logo_size)),
                                            devicePixelRatioF() * Canvas::Scale(this)));
            p.restore();
        }
        p.setPen(Theme::Ink());
        p.setFont(Theme::DisplayFont(29));
        p.drawText(QRectF(logo.right() + 12, logo.center().y() - 26, 260, 52),
                   Qt::AlignLeft | Qt::AlignVCenter, tr("Lichii"));
        if (Theme::Birthday()) {
            const qreal title_w = p.fontMetrics().horizontalAdvance(tr("Lichii"));
            const QString wish = tr("Happy birthday!");
            p.setFont(Theme::Font(20, 750));
            const qreal wish_w = p.fontMetrics().horizontalAdvance(wish) + 32;
            const QRectF pill(logo.right() + 12 + title_w + 20, logo.center().y() - 19, wish_w, 38);
            Theme::PaintGlass(p, pill, 19, Theme::Glass(), Theme::Focus(), 2.5);
            p.setPen(Theme::Ink());
            p.drawText(pill, Qt::AlignCenter, wish);
        }

        const QRectF discord = DiscordRect();
        const bool focus = zone == Zone::Top && top_selected == 1 && !HasOverlay();
        Theme::PaintGlass(p, discord, discord.height() / 2, Theme::Glass(),
                          focus ? focus_color : Theme::GlassEdge(), focus ? 3.0 : 1.5);
        const QRectF glyph(discord.left() + 18, discord.center().y() - 10, 24, 21);
        PaintBubble(p, glyph, focus ? Theme::Ink() : Theme::InkSoft());
        p.setPen(focus ? Theme::Ink() : Theme::InkSoft());
        p.setFont(Theme::Font(15, 650));
        if (discord.width() > 100) {
            p.drawText(discord.adjusted(50, 0, -12, 0), Qt::AlignLeft | Qt::AlignVCenter,
                       tr("Discord"));
        }
    }

    // Tiles of the current page; empty slots are faint placeholders.
    p.save();
    p.translate(offset, 0);
    const QFont name_font = Theme::Font(15, 650);
    // One tile with its TV effect, moved by `transform` (shaking, carried, walking, hanging).
    const auto paint_tile = [&](int index, QRectF r, bool focus, const QTransform& transform,
                                qreal legs, qreal stride) {
        const Tile& tile = tiles[index];
        TileEffect::Kind kind = TileEffect::Kind::None;
        qreal progress = 0;
        if (const auto it = effects.constFind(tile.path); it != effects.cend() && !focus &&
                                                          it->kind != TileEffect::Kind::None &&
                                                          it->duration > 0) {
            kind = it->kind;
            progress = std::clamp(static_cast<qreal>(now - it->start) / it->duration, 0.0, 1.0);
        }
        p.save();
        p.setTransform(transform, true);
        if (legs > 0) {
            PaintLegs(p, r, legs, stride);
        }
        if (IsBlank(tile)) {
            // An empty set: faint glass that flickers with its own TV effects.
            Theme::PaintGlass(p, r, 18, Theme::Placeholder(),
                              focus ? focus_color : Theme::GlassEdge(), focus ? 4.0 : 1.2);
            if (kind != TileEffect::Kind::None) {
                PaintWithEffect(p, r.adjusted(7, 7, -7, -7), 13, PaintEmptyScreen, kind,
                                progress, devicePixelRatioF() * Canvas::Scale(this), true);
            }
            p.restore();
            return;
        }
        // A shivering tile also nudges its frame a little.
        QRectF frame_rect = r;
        if (kind == TileEffect::Kind::Wobble) {
            frame_rect.translate(std::sin(progress * 5 * std::numbers::pi) * 1.5 *
                                     std::sin(progress * std::numbers::pi),
                                 0);
        }
        const bool suspended = IsSuspendedTile(tile);
        const QColor edge = focus       ? focus_color
                            : suspended ? Theme::PlayerColor(0).darker(130)
                                        : Theme::GlassEdge();
        Theme::PaintGlass(p, frame_rect, 18, Theme::Glass(), edge,
                          focus ? 4.0 : suspended ? 2.5 : 1.5);
        PaintArtWithEffect(p, frame_rect.adjusted(7, 7, -7, -7), tile, 13,
                           suspended ? suspended_frame : QImage{}, kind, progress,
                           (devicePixelRatioF() * Canvas::Scale(this)));
        if (suspended) {
            const QString badge = tr("Suspended");
            p.setFont(Theme::Font(12, 700));
            const qreal bw = p.fontMetrics().horizontalAdvance(badge) + 20;
            const QRectF b(r.left() + 14, r.top() + 14, bw, 24);
            p.setPen(Qt::NoPen);
            p.setBrush(Theme::PlayerColor(0));
            p.drawRoundedRect(b, 12, 12);
            p.setPen(Qt::white);
            p.drawText(b, Qt::AlignCenter, badge);
        }
        p.restore();
    };
    QRectF selected_rect;
    int lifted = -1;
    QRectF lifted_rect;
    QTransform lifted_transform;
    QList<int> walkers; // Walking or hanging tiles, drawn over the others.
    for (int slot = 0; slot < page_size; ++slot) {
        const int index = page * page_size + slot;
        QRectF r = TileRect(slot);
        if (index >= tiles.size()) {
            Theme::PaintGlass(p, r, 18, Theme::Placeholder(), Theme::GlassEdge(), 1.2);
            // Empty sets flicker now and then too.
            if (const auto it = effects.constFind(QStringLiteral("#slot%1").arg(slot));
                it != effects.cend() && it->kind != TileEffect::Kind::None && it->duration > 0) {
                const qreal progress =
                    std::clamp(static_cast<qreal>(now - it->start) / it->duration, 0.0, 1.0);
                PaintWithEffect(p, r.adjusted(7, 7, -7, -7), 13, PaintEmptyScreen, it->kind,
                                progress, (devicePixelRatioF() * Canvas::Scale(this)), true);
            }
            continue;
        }
        const Tile& tile = tiles[index];
        const bool walking = (antic.kind == Antic::Kind::Walk ||
                              antic.kind == Antic::Kind::Hinge) &&
                             antic.path == tile.path;
        if (tile.path == missing_path || walking) {
            // A dashed outline where the tile (or empty set) was.
            p.setPen(QPen(Theme::GlassEdge(), 2, Qt::DashLine));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(r, 18, 18);
            if (walking) {
                walkers.push_back(index);
            }
            continue;
        }
        const bool focus = zone == Zone::Grid && index == selected;
        if (focus && !editing) {
            const qreal g = grow.state() == QAbstractAnimation::Running
                                ? grow.currentValue().toReal()
                                : 1.0;
            const qreal d = 0.05 * g;
            r = r.adjusted(-r.width() * d / 2, -r.height() * d / 2, r.width() * d / 2,
                           r.height() * d / 2);
            selected_rect = r;
        }
        QTransform transform;
        if (Theme::Birthday() && !editing) {
            // Birthday: every tile sways side to side together, tilting from its base.
            const QPointF base(r.center().x(), r.bottom());
            transform.translate(base.x(), base.y());
            transform.rotate(4.0 * std::sin(now * 2 * std::numbers::pi / 1800.0));
            transform.translate(-base.x(), -base.y());
        }
        if (editing && index != 0) {
            const QPointF c = r.center();
            if (carrying && index == selected) {
                // Lifted a little; with the mouse it follows the pointer. Drawn last, on top.
                const QPointF to = mouse_dragging ? drag_pos : c;
                transform.translate(to.x(), to.y());
                transform.scale(1.1, 1.1);
                transform.rotate(2.5 * std::sin(now * 0.02));
                transform.translate(-c.x(), -c.y());
                lifted = index;
                lifted_rect = r;
                lifted_transform = transform;
                continue;
            }
            // Every tile shakes, each a little out of step with the others.
            transform.translate(c.x(), c.y());
            transform.rotate(1.8 * std::sin(now * 0.028 + index * 1.7));
            transform.translate(-c.x(), -c.y());
        }
        paint_tile(index, r, focus, transform, 0, 0);
    }
    for (const int index : walkers) {
        QTransform transform;
        qreal legs = 0;
        qreal stride = 0;
        const QRectF r = TileRect(index % page_size);
        AnticTransform(r, now, transform, legs, stride);
        paint_tile(index, r, false, transform, legs, stride);
    }
    if (lifted >= 0) {
        paint_tile(lifted, lifted_rect, true, lifted_transform, 0, 0);
    }
    // The focused tile's name sits on a label below it.
    if (!editing && !selected_rect.isNull() && selected >= 0 && selected < tiles.size() &&
        !IsBlank(tiles[selected])) {
        p.setFont(name_font);
        // At most the canvas less its margins and the label's padding: a small window's canvas
        // can be narrower than a wide tile's name.
        const qreal canvas_width = Canvas::Width(this);
        const qreal room = std::min(selected_rect.width() * 1.4, canvas_width - 16.0 - 28.0);
        const QString name = p.fontMetrics().elidedText(tiles[selected].title, Qt::ElideRight,
                                                        std::max(static_cast<int>(room), 0));
        const qreal w = p.fontMetrics().horizontalAdvance(name) + 28;
        QRectF label(selected_rect.center().x() - w / 2, selected_rect.bottom() - 18, w, 34);
        label.moveLeft(std::clamp(label.left(), 8.0, std::max(8.0, canvas_width - w - 8.0)));
        Theme::PaintGlass(p, label, 17, Theme::Glass(), focus_color, 2);
        p.setPen(Theme::Ink());
        p.drawText(label, Qt::AlignCenter, name);
    }
    p.restore();

    if (tiles.isEmpty() && page == 0) {
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(18, 600));
        p.drawText(GridArea(), Qt::AlignCenter,
                   games->IsPopulating() ? tr("Looking for games…")
                                         : tr("No games yet. Choose \"Add games\" below."));
    }

    // Page dots and the two arrows, which the focus can rest on.
    {
        p.setPen(Qt::NoPen);
        const QRectF area = GridArea();
        // The dots sit between the arrows; when they don't fit, the page number shows instead.
        const qreal dots_room = ArrowRect(false).left() - ArrowRect(true).right() - 40;
        if (pages * 18 <= dots_room) {
            for (int i = 0; i < pages; ++i) {
                const qreal x = Canvas::Width(this) / 2.0 + (i - (pages - 1) / 2.0) * 18;
                p.setBrush(i == page ? Theme::Ink() : Theme::InkSoft());
                p.drawEllipse(QPointF(x, area.bottom() + 24), i == page ? 5 : 3.5,
                              i == page ? 5 : 3.5);
            }
        } else {
            p.setPen(Theme::Ink());
            p.setFont(Theme::Font(15, 650));
            p.drawText(QRectF(0, area.bottom() + 12, Canvas::Width(this), 24), Qt::AlignCenter,
                       tr("%1 / %2").arg(page + 1).arg(pages));
            p.setPen(Qt::NoPen);
        }
        const auto arrow = [&](bool left, bool enabled) {
            const QRectF r = ArrowRect(left);
            const bool focus = zone == (left ? Zone::LeftArrow : Zone::RightArrow) && !HasOverlay();
            Theme::PaintGlass(p, r, r.height() / 2,
                              enabled || focus ? Theme::Glass() : Theme::Placeholder(),
                              focus ? focus_color : Theme::GlassEdge(), focus ? 4.0 : 1.5);
            const qreal cx = r.center().x() + (left ? -2 : 2);
            const qreal cy = r.center().y();
            const qreal s = 11;
            QPainterPath tri;
            if (left) {
                tri.moveTo(cx + s / 2, cy - s);
                tri.lineTo(cx - s / 2, cy);
                tri.lineTo(cx + s / 2, cy + s);
            } else {
                tri.moveTo(cx - s / 2, cy - s);
                tri.lineTo(cx + s / 2, cy);
                tri.lineTo(cx - s / 2, cy + s);
            }
            p.setPen(QPen(enabled ? (focus ? focus_color : Theme::Ink()) : Theme::InkSoft(), 4,
                          Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
            p.setBrush(Qt::NoBrush);
            p.drawPath(tri);
            p.setPen(Qt::NoPen);
        };
        arrow(true, page > 0);
        arrow(false, page < pages - 1);
    }

    // Bottom bar: a wide glass shelf with the clock in the middle (or just icons and the clock).
    const QRectF bar = BarArea();
    const bool icons = BarIcons();
    if (!icons) {
        QPainterPath shelf;
        shelf.moveTo(bar.left(), bar.top() + 22);
        shelf.cubicTo(bar.width() * 0.3, bar.top() + 22, bar.width() * 0.35, bar.top(),
                      bar.center().x(), bar.top());
        shelf.cubicTo(bar.width() * 0.65, bar.top(), bar.width() * 0.7, bar.top() + 22,
                      bar.right(), bar.top() + 22);
        shelf.lineTo(bar.bottomRight());
        shelf.lineTo(bar.bottomLeft());
        shelf.closeSubpath();
        p.fillPath(shelf, Theme::Glass());
        p.setPen(QPen(Theme::GlassEdge(), 1.5));
        p.drawPath(shelf);
    }

    const QDateTime clock = QDateTime::currentDateTime();
    if (!Compact()) {
        p.setPen(Theme::Ink());
        p.setFont(Theme::Font(30, 700));
        p.drawText(QRectF(bar.center().x() - 160, bar.top() + 22, 320, 40), Qt::AlignCenter,
                   QLocale().toString(clock.time(), QLocale::ShortFormat));
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(14, 600));
        p.drawText(QRectF(bar.center().x() - 160, bar.top() + 62, 320, 24), Qt::AlignCenter,
                   QLocale().toString(clock.date(), QStringLiteral("ddd d MMM")));
    }

    for (int i = 0; i < static_cast<int>(BarButton::Count); ++i) {
        const QRectF r = BarButtonRect(i);
        const bool focus = zone == Zone::Bar && i == bar_selected && !HasOverlay();
        Theme::PaintGlass(p, r, r.height() / 2, Theme::Glass(),
                          focus ? focus_color : Theme::GlassEdge(), focus ? 4.0 : 1.5);
        if (icons) {
            static constexpr std::array<const char16_t*, 4> names{
                u"gear-six", u"game-controller", u"folder-open", u"users"};
            const int size = 32;
            const QPixmap icon = Spotlight::IconPixmap(
                QStringView(names[static_cast<std::size_t>(i)]), size,
                focus ? focus_color : Theme::Ink(), devicePixelRatioF() * Canvas::Scale(this));
            const QRectF spot(r.center().x() - size / 2.0, r.center().y() - size / 2.0, size,
                              size);
            p.drawPixmap(spot, icon, QRectF(icon.rect()));
            if (focus) {
                // The name above the focused icon.
                p.setPen(Theme::Ink());
                p.setFont(Theme::Font(13, 650));
                p.drawText(QRectF(r.center().x() - 90, r.top() - 26, 180, 22), Qt::AlignCenter,
                           BarLabel(i));
            }
            continue;
        }
        p.setPen(focus ? Theme::Ink() : Theme::InkSoft());
        p.setFont(Theme::Font(r.width() < 130 ? 12 : 15, 650));
        p.drawText(r, Qt::AlignCenter,
                   p.fontMetrics().elidedText(BarLabel(i), Qt::ElideRight,
                                              static_cast<int>(r.width() - 12)));
    }

    if (editing) {
        const QRectF hint(0, GridArea().bottom() + 40, Canvas::Width(this), 26);
        p.setPen(Theme::Ink());
        p.setFont(Theme::Font(15, 650));
        p.drawText(hint, Qt::AlignCenter,
                   carrying ? tr("Move the tile with the d-pad or drag it. A puts it down.")
                            : tr("Rearranging: A picks a tile up. B or Esc when done. The first "
                                 "tile stays first."));
    }

    // The falling logo: drops like an apple, then floats slowly back down into place.
    if (antic.kind == Antic::Kind::LogoFall && !intro_page) {
        const QRectF logo = LogoRect();
        const qreal u = static_cast<qreal>(now - antic.start);
        p.save();
        bool visible = true;
        if (u < 1000) {
            const qreal t = u / 1000;
            const qreal drop = (Canvas::Height(this) - logo.top() + 80) * t * t;
            p.translate(logo.center() + QPointF(30 * t, drop));
            p.rotate(60 * t * t);
            p.translate(-logo.center());
        } else if (u < 1500) {
            visible = false;
        } else {
            const qreal v =
                QEasingCurve(QEasingCurve::OutCubic).valueForProgress(std::min(1.0, (u - 1500) / 1900));
            const qreal from = -(logo.bottom() + 40);
            p.translate(logo.center() + QPointF(0, from * (1 - v)));
            p.rotate(8 * std::sin(v * 3 * std::numbers::pi) * (1 - v));
            p.translate(-logo.center());
        }
        if (visible) {
            const QPixmap image = QIcon(QStringLiteral(":/img/lichii.ico"))
                                      .pixmap(QSize(int(logo.width()), int(logo.height())),
                                              devicePixelRatioF() * Canvas::Scale(this));
            p.drawPixmap(logo, image, QRectF(image.rect()));
        }
        p.restore();
    }
}

// ----- Banner -----

Banner::Banner(const Tile& tile_, bool suspended_, const QImage& frame_, const QString& playtime,
               const QRectF& from_, QWidget* parent)
    : QWidget(parent), tile(tile_), suspended(suspended_), frame(frame_),
      playtime_text(playtime), from(from_) {
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    intro.setStartValue(0.0);
    intro.setEndValue(1.0);
    intro.setDuration(Motion::Ms(380));
    intro.setEasingCurve(QEasingCurve::OutCubic);
    connect(&intro, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
    intro.start();
    // A slow drift of the art and the refresh band rolling down the screen.
    drift.setStartValue(0.0);
    drift.setEndValue(1.0);
    drift.setDuration(16000);
    drift.setLoopCount(-1);
    connect(&drift, &QVariantAnimation::valueChanged, this, qOverload<>(&QWidget::update));
    drift.start();
    age.start();
    connect(&Spotlight::HeroArt::Instance(), &Spotlight::HeroArt::Ready, this,
            qOverload<>(&QWidget::update));
    const auto buttons = Buttons();
    selected = static_cast<int>(buttons.indexOf(Button::Play));
    Announce();
}

QList<Banner::Button> Banner::Buttons() const {
    // Left to right as they sit on the shelf: Menu on the left, Start on the right.
    if (suspended) {
        return {Button::Back, Button::Settings, Button::Close, Button::Play};
    }
    return {Button::Back, Button::Settings, Button::Play};
}

QString Banner::Label(Button button) const {
    if (button == Button::Play) {
        return suspended ? tr("Resume") : tr("Start");
    }
    if (button == Button::Close) {
        return tr("Close game");
    }
    return button == Button::Settings ? tr("Settings") : tr("Menu");
}

void Banner::Announce() {
    const auto buttons = Buttons();
    if (selected < 0 || selected >= buttons.size()) {
        return;
    }
    const QString name = tr("%1: %2, button %3 of %4")
                             .arg(tile.title, Label(buttons[selected]))
                             .arg(selected + 1)
                             .arg(buttons.size());
    if (accessibleName() != name) {
        setAccessibleName(name);
    }
    const QString description = GameDetails();
    if (accessibleDescription() != description) {
        setAccessibleDescription(description);
    }
}

void Banner::RefreshVersion(const Tile& current) {
    if (!suspended && current.path == tile.path && current.program_id == tile.program_id &&
        current.version != tile.version) {
        tile.version = current.version;
        Announce();
        update();
    }
}

QString Banner::GameDetails() const {
    QStringList details;
    if (suspended) {
        details << tr("Suspended");
    }
    if (!tile.version.isEmpty()) {
        details << tr("Version %1").arg(tile.version);
    }
    if (!playtime_text.isEmpty()) {
        details << playtime_text;
    }
    return details.join(QStringLiteral(" · "));
}

QRectF Banner::ScreenRect() const {
    const qreal margin = std::max(48.0, Canvas::Width(this) * 0.08);
    return QRectF(margin, 40, Canvas::Width(this) - 2 * margin, Canvas::Height(this) * 0.6);
}

QRectF Banner::ButtonRect(int index) const {
    const auto buttons = Buttons();
    if (index < 0 || index >= buttons.size()) {
        return {};
    }
    const qreal margin = std::max(48.0, Canvas::Width(this) * 0.08);
    const qreal big_w = std::clamp(Canvas::Width(this) * 0.2, 110.0, 340.0);
    const qreal big_h = Canvas::Width(this) < 800 ? 60 : 80;
    const qreal y = Canvas::Height(this) - big_h - std::max(30.0, Canvas::Height(this) * 0.045);
    switch (buttons[index]) {
    case Button::Back:
        return QRectF(margin, y, big_w, big_h);
    case Button::Play:
        return QRectF(Canvas::Width(this) - margin - big_w, y, big_w, big_h);
    case Button::Settings:
    case Button::Close: {
        // The smaller buttons share the middle of the shelf.
        const int small = suspended ? 2 : 1;
        const int at = buttons[index] == Button::Settings ? 0 : 1;
        const qreal w = std::clamp(Canvas::Width(this) * 0.13, 90.0, 230.0);
        const qreal h = Canvas::Width(this) < 800 ? 48 : 60;
        const qreal gap = 18;
        const qreal total = w * small + gap * (small - 1);
        return QRectF((Canvas::Width(this) - total) / 2 + at * (w + gap), y + (big_h - h) / 2, w, h);
    }
    }
    return {};
}

int Banner::ButtonAt(QPoint position) const {
    for (int i = 0; i < Buttons().size(); ++i) {
        if (ButtonRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

void Banner::Press(int index) {
    const auto buttons = Buttons();
    if (index < 0 || index >= buttons.size()) {
        return;
    }
    Sounds::Click();
    switch (buttons[index]) {
    case Button::Play:
        if (suspended) {
            emit ResumeRequested();
        } else {
            emit PlayRequested();
        }
        break;
    case Button::Close:
        emit CloseGameRequested();
        break;
    case Button::Settings:
        emit SettingsRequested();
        break;
    case Button::Back:
        emit BackRequested();
        break;
    }
}

bool Banner::event(QEvent* event) {
    if (IsEscape(event)) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void Banner::keyPressEvent(QKeyEvent* event) {
    const int count = static_cast<int>(Buttons().size());
    const int before = selected;
    const auto tick = qScopeGuard([this, before] {
        if (selected != before) {
            Sounds::Hover();
        }
    });
    if (event->key() != Qt::Key_Return && event->key() != Qt::Key_Enter) {
        focus_player = -1;
    }
    switch (event->key()) {
    case Qt::Key_Left:
    case Qt::Key_Backtab:
        selected = std::max(0, selected - 1);
        Announce();
        update();
        break;
    case Qt::Key_Right:
    case Qt::Key_Tab:
        selected = std::min(count - 1, selected + 1);
        Announce();
        update();
        break;
    case Qt::Key_Up:
    case Qt::Key_Down:
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        // The press that opened this page (or a second one bouncing in with it) doesn't start
        // the game, nor does that key's repeat while it is held.
        if (!event->isAutoRepeat() && age.elapsed() >= QuietMs) {
            Press(selected);
        }
        break;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (!event->isAutoRepeat()) {
            Sounds::Click();
            emit BackRequested();
        }
        break;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    event->accept();
}

void Banner::mouseMoveEvent(QMouseEvent* event) {
    focus_player = event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    const int b = ButtonAt(Canvas::Map(this, event->position()));
    setCursor(b >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    if (b >= 0 && b != selected) {
        selected = b;
        Sounds::Hover();
        Announce();
    }
    update();
}

void Banner::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::LeftButton) {
        if (const int b = ButtonAt(Canvas::Map(this, event->position())); b >= 0 && age.elapsed() >= QuietMs) {
            Press(b);
        }
    } else if (event->button() == Qt::RightButton || event->button() == Qt::BackButton) {
        emit BackRequested();
    }
}

void Banner::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal t = intro.state() == QAbstractAnimation::Running ? intro.currentValue().toReal() : 1.0;
    const qreal d = drift.currentValue().toReal();
    const qint64 alive = age.elapsed();
    const QColor focus_color =
        focus_player >= 0 ? Theme::PlayerColor(focus_player) : Theme::Focus();

    // The room: the Channel backdrop, a little darker, so the set stands out.
    Art::PaintBackdrop(p, Canvas::Rect(this));
    p.fillRect(Canvas::Rect(this), Theme::Light() ? QColor(0x1a, 0x2a, 0x40, static_cast<int>(18 * t))
                                      : QColor(0, 0, 0, static_cast<int>(70 * t)));

    // The set grows out of the tile it was opened from.
    const QRectF target = ScreenRect();
    QRectF screen = target;
    if (!from.isNull() && t < 1.0) {
        const auto mix = [t](qreal a, qreal b) { return a + (b - a) * t; };
        screen = QRectF(QPointF(mix(from.left(), target.left()), mix(from.top(), target.top())),
                        QPointF(mix(from.right(), target.right()),
                                mix(from.bottom(), target.bottom())));
    }
    const qreal radius = 26 * std::max(0.4, t);
    const qreal bezel = 16 * std::max(0.3, t);

    // Bezel: a dark glossy frame with a light rim, like the front of a television.
    const QRectF frame_rect = screen.adjusted(-bezel, -bezel, bezel, bezel);
    {
        QPainterPath body;
        body.addRoundedRect(frame_rect, radius + bezel * 0.6, radius + bezel * 0.6);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 60));
        p.drawPath(body.translated(0, 8));
        QLinearGradient shell(frame_rect.topLeft(), frame_rect.bottomLeft());
        shell.setColorAt(0.0, Theme::Light() ? QColor(0xf4, 0xf6, 0xf9) : QColor(0x3a, 0x3e, 0x48));
        shell.setColorAt(1.0, Theme::Light() ? QColor(0xc9, 0xcf, 0xd8) : QColor(0x1a, 0x1c, 0x22));
        p.fillPath(body, shell);
        p.setPen(QPen(Theme::GlassEdge(), 1.5));
        p.drawPath(body);
    }

    // The picture, with a slow side-to-side drift.
    QPainterPath glass;
    glass.addRoundedRect(screen, radius, radius);
    p.save();
    p.setClipPath(glass);
    p.fillRect(screen, Qt::black);
    const qreal sway = std::sin(d * 2 * std::numbers::pi) * screen.width() * 0.012;
    PaintBannerArt(p, screen.adjusted(-24 + sway, 0, 24 + sway, 0), tile, frame);

    // Scanlines.
    p.setPen(QPen(QColor(0, 0, 0, 34), 1));
    for (qreal y = screen.top() + 1; y < screen.bottom(); y += 3) {
        p.drawLine(QPointF(screen.left(), y), QPointF(screen.right(), y));
    }
    // A faint brighter band rolls down the screen now and then.
    {
        const qreal band_y = screen.top() - screen.height() * 0.3 + std::fmod(d * 3, 1.0) *
                                                                       screen.height() * 1.6;
        QLinearGradient band(QPointF(0, band_y - 40), QPointF(0, band_y + 40));
        band.setColorAt(0.0, QColor(255, 255, 255, 0));
        band.setColorAt(0.5, QColor(255, 255, 255, 16));
        band.setColorAt(1.0, QColor(255, 255, 255, 0));
        p.fillRect(QRectF(screen.left(), band_y - 40, screen.width(), 80), band);
    }
    // Darker corners, like a curved tube.
    {
        QRadialGradient vignette(screen.center(), std::hypot(screen.width(), screen.height()) / 2);
        vignette.setColorAt(0.0, QColor(0, 0, 0, 0));
        vignette.setColorAt(0.65, QColor(0, 0, 0, 0));
        vignette.setColorAt(1.0, QColor(0, 0, 0, Theme::Light() ? 95 : 150));
        p.fillRect(screen, vignette);
    }
    // A burst of static as the channel tunes in.
    if (alive < 420) {
        const qreal fade = 1.0 - alive / 420.0;
        auto* random = QRandomGenerator::global();
        p.setPen(Qt::NoPen);
        const int specks = static_cast<int>(screen.width() * screen.height() / 140 * fade);
        for (int i = 0; i < specks; ++i) {
            const int grey = random->bounded(256);
            p.setBrush(QColor(grey, grey, grey, static_cast<int>(200 * fade)));
            p.drawRect(QRectF(screen.left() + random->bounded(screen.width()),
                              screen.top() + random->bounded(screen.height()), 3, 2));
        }
        update();
    }
    // Reflection on the glass.
    {
        QLinearGradient shine(screen.topLeft(), screen.center());
        shine.setColorAt(0.0, QColor(255, 255, 255, 34));
        shine.setColorAt(1.0, QColor(255, 255, 255, 0));
        p.fillRect(screen, shine);
    }
    p.restore();
    p.setPen(QPen(QColor(0, 0, 0, 90), 2));
    p.setBrush(Qt::NoBrush);
    p.drawPath(glass);

    p.setOpacity(t);
    // Title and playtime under the set.
    const qreal margin = std::max(48.0, Canvas::Width(this) * 0.08);
    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(32, 750));
    const QRectF title(margin, target.bottom() + bezel + 14, Canvas::Width(this) - 2 * margin, 46);
    p.drawText(title, Qt::AlignHCenter | Qt::AlignVCenter,
               p.fontMetrics().elidedText(tile.title, Qt::ElideRight, static_cast<int>(title.width())));
    const QString detail = GameDetails();
    if (!detail.isEmpty()) {
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(16, 600));
        p.drawText(QRectF(margin, title.bottom(), Canvas::Width(this) - 2 * margin, 26), Qt::AlignCenter,
                   detail);
    }

    // The shelf the buttons sit on, curved like the home screen's bar.
    {
        const qreal top = ButtonRect(0).top() - 26;
        const QRectF shelf_rect(0, top, Canvas::Width(this), Canvas::Height(this) - top);
        QPainterPath shelf;
        shelf.moveTo(shelf_rect.left(), shelf_rect.top() + 20);
        shelf.cubicTo(Canvas::Width(this) * 0.3, shelf_rect.top() + 20, Canvas::Width(this) * 0.35, shelf_rect.top(),
                      Canvas::Width(this) / 2.0, shelf_rect.top());
        shelf.cubicTo(Canvas::Width(this) * 0.65, shelf_rect.top(), Canvas::Width(this) * 0.7, shelf_rect.top() + 20,
                      shelf_rect.right(), shelf_rect.top() + 20);
        shelf.lineTo(shelf_rect.bottomRight());
        shelf.lineTo(shelf_rect.bottomLeft());
        shelf.closeSubpath();
        p.fillPath(shelf, Theme::Glass());
        p.setPen(QPen(Theme::GlassEdge(), 1.5));
        p.drawPath(shelf);
    }

    const auto buttons = Buttons();
    for (int i = 0; i < buttons.size(); ++i) {
        const QRectF r = ButtonRect(i);
        const bool focus = i == selected;
        const bool big = buttons[i] == Button::Play || buttons[i] == Button::Back;
        Theme::PaintGlass(p, r, r.height() / 2, Theme::Glass(),
                          focus ? focus_color : Theme::GlassEdge(), focus ? 4.0 : 1.5);
        const QString label = Label(buttons[i]);
        p.setPen(buttons[i] == Button::Play ? Theme::Highlight().darker(Theme::Light() ? 130 : 100)
                                            : Theme::Ink());
        p.setFont(Theme::Font(big ? (r.width() < 180 ? 17 : 22) : (r.width() < 130 ? 12 : 16), 750));
        p.drawText(r, Qt::AlignCenter,
                   p.fontMetrics().elidedText(label, Qt::ElideRight, static_cast<int>(r.width() - 10)));
    }
    p.setOpacity(1.0);
}

// ----- MultiplayerPanel -----

MultiplayerPanel::MultiplayerPanel(QMenu* menu, QWidget* parent) : QWidget(parent) {
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    for (QAction* action : menu->actions()) {
        if (!action->isSeparator() && action->isVisible() && action->menu() == nullptr) {
            actions.append(action);
        }
    }
    for (int i = 0; i < actions.size(); ++i) {
        if (actions[i]->isEnabled()) {
            selected = i;
            break;
        }
    }
    Announce();
}

QString MultiplayerPanel::RowLabel(int index) const {
    QString text = index == actions.size() ? tr("Close") : actions[index]->text();
    text.remove(QLatin1Char('&'));
    if (text.endsWith(QStringLiteral("..."))) {
        text.chop(3);
    }
    return text;
}

void MultiplayerPanel::Announce() {
    const int rows = static_cast<int>(actions.size()) + 1;
    if (selected < 0 || selected >= rows) {
        return;
    }
    const QString name =
        tr("Multiplayer: %1, %2 of %3").arg(RowLabel(selected)).arg(selected + 1).arg(rows);
    if (accessibleName() != name) {
        setAccessibleName(name);
    }
    const bool enabled = selected == actions.size() || actions[selected]->isEnabled();
    const QString description = enabled ? QString{} : tr("Unavailable");
    if (accessibleDescription() != description) {
        setAccessibleDescription(description);
    }
}

QRectF MultiplayerPanel::PanelRect() const {
    const qreal w = std::clamp(Canvas::Width(this) * 0.42, 380.0, 620.0);
    const qreal h = 110 + 64.0 * std::max<qsizetype>(1, actions.size()) + 80;
    return QRectF((Canvas::Width(this) - w) / 2, (Canvas::Height(this) - h) / 2, w, h);
}

QRectF MultiplayerPanel::RowRect(int index) const {
    const QRectF panel = PanelRect();
    if (index == actions.size()) {
        // The Close row at the bottom.
        return QRectF(panel.center().x() - 90, panel.bottom() - 74, 180, 52);
    }
    return QRectF(panel.left() + 28, panel.top() + 96 + index * 64, panel.width() - 56, 54);
}

int MultiplayerPanel::RowAt(QPoint position) const {
    for (int i = 0; i <= actions.size(); ++i) {
        if (RowRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

void MultiplayerPanel::Trigger(int index) {
    if (index >= 0 && (index == actions.size() || actions[index]->isEnabled())) {
        Sounds::Click();
    }
    if (index == actions.size()) {
        emit Closed();
        return;
    }
    if (index < 0 || index > actions.size() || !actions[index]->isEnabled()) {
        return;
    }
    QPointer<QAction> action = actions[index];
    emit Closed();
    // Let the panel close before the action opens its own window.
    QTimer::singleShot(0, action, [action] {
        if (action) {
            action->trigger();
        }
    });
}

bool MultiplayerPanel::event(QEvent* event) {
    if (IsEscape(event)) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void MultiplayerPanel::keyPressEvent(QKeyEvent* event) {
    const int rows = static_cast<int>(actions.size()) + 1;
    const int before = selected;
    const auto tick = qScopeGuard([this, before] {
        if (selected != before) {
            Sounds::Hover();
            Announce();
        }
    });
    if (event->key() != Qt::Key_Return && event->key() != Qt::Key_Enter) {
        focus_player = -1;
    }
    switch (event->key()) {
    case Qt::Key_Up:
    case Qt::Key_Backtab:
        selected = std::max(0, selected - 1);
        update();
        break;
    case Qt::Key_Down:
    case Qt::Key_Tab:
        selected = std::min(rows - 1, selected + 1);
        update();
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        // A held key's repeat (the one that opened this panel, say) doesn't press again.
        if (!event->isAutoRepeat()) {
            Trigger(selected);
        }
        break;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (!event->isAutoRepeat()) {
            emit Closed();
        }
        break;
    case Qt::Key_Left:
    case Qt::Key_Right:
        break;
    default:
        QWidget::keyPressEvent(event);
        return;
    }
    event->accept();
}

void MultiplayerPanel::mouseMoveEvent(QMouseEvent* event) {
    focus_player =
        event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    const int row = RowAt(Canvas::Map(this, event->position()));
    setCursor(row >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
    if (row >= 0 && row != selected) {
        selected = row;
        Sounds::Hover();
        Announce();
        update();
    }
}

void MultiplayerPanel::mousePressEvent(QMouseEvent* event) {
    if (event->button() == Qt::RightButton || event->button() == Qt::BackButton) {
        emit Closed();
        return;
    }
    if (event->button() != Qt::LeftButton) {
        return;
    }
    if (const int row = RowAt(Canvas::Map(this, event->position())); row >= 0) {
        Trigger(row);
    } else if (!PanelRect().contains(Canvas::Map(this, event->position()))) {
        emit Closed();
    }
}

void MultiplayerPanel::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    p.fillRect(Canvas::Rect(this), Theme::Light() ? QColor(0x1a, 0x2a, 0x40, 60) : QColor(0, 0, 0, 140));
    const QRectF panel = PanelRect();
    Theme::PaintGlass(p, panel, 28, Theme::Glass(), Theme::GlassEdge(), 1.5);
    const QColor focus_color =
        focus_player >= 0 ? Theme::PlayerColor(focus_player) : Theme::Focus();

    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(26, 750));
    p.drawText(QRectF(panel.left(), panel.top() + 24, panel.width(), 40), Qt::AlignCenter,
               tr("Multiplayer"));
    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(14, 600));
    p.drawText(QRectF(panel.left(), panel.top() + 62, panel.width(), 24), Qt::AlignCenter,
               tr("Play together online in rooms"));

    for (int i = 0; i <= actions.size(); ++i) {
        const QRectF r = RowRect(i);
        const bool focus = i == selected;
        const bool enabled = i == actions.size() || actions[i]->isEnabled();
        Theme::PaintGlass(p, r, r.height() / 2, enabled ? Theme::Glass() : Theme::Placeholder(),
                          focus ? focus_color : Theme::GlassEdge(), focus ? 4.0 : 1.2);
        p.setPen(enabled ? Theme::Ink() : Theme::InkSoft());
        p.setFont(Theme::Font(17, 650));
        p.drawText(r, Qt::AlignCenter, RowLabel(i));
    }
}

} // namespace Channel
