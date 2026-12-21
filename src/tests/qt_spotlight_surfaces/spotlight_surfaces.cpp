// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <limits>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QFile>
#include <QHeaderView>
#include <QHoverEvent>
#include <QImage>
#include <QLineEdit>
#include <QMenu>
#include <QPainter>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QTextStream>
#include <QVBoxLayout>
#include <QtTest/QtTest>

#include "core/frontend/framebuffer_layout.h"
#include "lichii/multiplayer/lobby_room_view.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/fullscreen_hint.h"
#include "lichii/spotlight/ingame_menu.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/style.h"
#include "lichii/spotlight/theme.h"

namespace {

double Luminance(QRgb pixel) {
    return 0.299 * qRed(pixel) + 0.587 * qGreen(pixel) + 0.114 * qBlue(pixel);
}

QString LoadStyleSheet() {
    QFile file(QStringLiteral(":lichii/style.qss"));
    if (!file.open(QFile::ReadOnly | QFile::Text)) {
        return {};
    }
    return QTextStream(&file).readAll();
}

void ApplyTheme(bool light, int background_tone) {
    Spotlight::SetLight(light);
    Spotlight::SetBackgroundTone(background_tone);
    Spotlight::ApplyAppStyle(true);
    qApp->setStyleSheet(Spotlight::ResolveStyleSheet(LoadStyleSheet()));
}

QImage RenderWidget(QWidget* widget, const QColor& backdrop) {
    const qreal dpr = widget->devicePixelRatioF();
    QImage image(qRound(widget->width() * dpr), qRound(widget->height() * dpr),
                 QImage::Format_ARGB32);
    image.setDevicePixelRatio(dpr);
    image.fill(backdrop);
    widget->render(&image, {}, {}, QWidget::DrawWindowBackground | QWidget::DrawChildren);
    return image;
}

// Measures the worst luminance spike along all four rounded corner arcs relative to the straight
// top border. Positive values indicate a double-blended bright dot (dark) or dark dot (light) at
// Qt's segmented border joins.
double MaxCornerArcSpike(const QImage& image, qreal radius_logical, bool light) {
    const qreal dpr = image.devicePixelRatioF();
    const int width = image.width();
    const int height = image.height();
    const int edge_band = std::max(2, qCeil(2.5 * dpr));

    double straight_ref = light ? std::numeric_limits<double>::max() : 0.0;
    for (int x = width / 3; x < (2 * width) / 3; ++x) {
        double col_ext = light ? std::numeric_limits<double>::max() : 0.0;
        for (int y = 0; y < std::min(height, edge_band); ++y) {
            const double lum = Luminance(image.pixel(x, y));
            col_ext = light ? std::min(col_ext, lum) : std::max(col_ext, lum);
        }
        straight_ref = light ? std::min(straight_ref, col_ext) : std::max(straight_ref, col_ext);
    }

    const double r = radius_logical * dpr;
    const int box = qCeil(r + 2.5 * dpr);
    struct Corner {
        double cx;
        double cy;
        int x0;
        int y0;
    };
    const Corner corners[] = {
        {r, r, 0, 0},
        {width - 1.0 - r, r, std::max(0, width - box), 0},
        {r, height - 1.0 - r, 0, std::max(0, height - box)},
        {width - 1.0 - r, height - 1.0 - r, std::max(0, width - box), std::max(0, height - box)},
    };

    double worst_spike = 0.0;
    for (const auto& corner : corners) {
        const int x1 = std::min(width, corner.x0 + box);
        const int y1 = std::min(height, corner.y0 + box);
        for (int y = corner.y0; y < y1; ++y) {
            for (int x = corner.x0; x < x1; ++x) {
                const double dist = std::hypot(x - corner.cx, y - corner.cy);
                if (dist < r - 2.0 * dpr || dist > r + 1.5 * dpr) {
                    continue;
                }
                const double lum = Luminance(image.pixel(x, y));
                const double spike = light ? (straight_ref - lum) : (lum - straight_ref);
                worst_spike = std::max(worst_spike, spike);
            }
        }
    }
    return worst_spike;
}

} // namespace

class SpotlightSurfacesTest final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        Spotlight::LoadFonts();
        Spotlight::InstallMenuStyle(*qApp);
    }

    void BigPictureFullscreenHints() {
        using Spotlight::FullscreenHint;
        const auto restore = qScopeGuard(
            [active = Spotlight::IsBigPictureActive()] { Spotlight::SetBigPictureActive(active); });
        QWidget game;
        game.resize(1280, 720);
        game.show();
        Spotlight::SetBigPictureActive(false);
        FullscreenHint shaders(FullscreenHint::Kind::Shaders, &game);
        FullscreenHint controls(FullscreenHint::Kind::Controls, &game);
        shaders.ShowShaders(&game, 190);
        QCOMPARE(shaders.windowType(), Qt::Tool);
        shaders.hide();

        Spotlight::SetBigPictureActive(true);
        shaders.ShowShaders(&game, 190);
        QVERIFY(shaders.isVisible());
        QCOMPARE(shaders.windowType(), Qt::ToolTip);
        QVERIFY(!QApplication::activePopupWidget());
        QVERIFY(shaders.windowFlags().testFlag(Qt::WindowTransparentForInput));
        QVERIFY(shaders.windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus));
        const auto corner = game.mapToGlobal(game.rect().topRight());
        QVERIFY(shaders.geometry().right() < corner.x());
        QVERIFY(shaders.geometry().right() > corner.x() - 40);
        QVERIFY(shaders.geometry().top() > corner.y());
        QVERIFY(shaders.geometry().top() < corner.y() + 40);
        shaders.SetShaderCount(1);
        QVERIFY(shaders.isVisible());
        shaders.SetShaderCount(0);
        QVERIFY(!shaders.isVisible());

        controls.ShowControls(&game, {}, QStringLiteral("Guide"), {});
        QCOMPARE(controls.windowType(), Qt::ToolTip);
        QVERIFY(!QApplication::activePopupWidget());
        QTest::mouseClick(&controls, Qt::LeftButton, Qt::NoModifier,
                          controls.DismissRect().center());
        QVERIFY(!controls.isVisible());

        Spotlight::SetBigPictureActive(false);
        shaders.ShowShaders(&game, 103);
        QCOMPARE(shaders.windowType(), Qt::Tool);
        QVERIFY(shaders.isVisible());
    }

    void ResolvedRoundedBorderTokensAreOpaque() {
        QCOMPARE(Spotlight::Color::BlendOver(QColor(255, 255, 255, 255), QColor(10, 20, 30)),
                 QColor(255, 255, 255, 255));
        QCOMPARE(Spotlight::Color::BlendOver(QColor(255, 255, 255, 0), QColor(10, 20, 30)),
                 QColor(10, 20, 30, 255));
        QCOMPARE(Spotlight::Color::BlendOver(QColor(255, 255, 255, 128), QColor(0, 0, 0)),
                 QColor(128, 128, 128, 255));

        const QString tokens = QStringLiteral(
            "@menuStroke@ @stroke@ @strokeSubtle@ @strokeHover@ @strokeFocus@ "
            "@accentFocusStroke@ @accentCustomStroke@");
        const QRegularExpression rgba_re(QStringLiteral("rgba\\((\\d+),(\\d+),(\\d+),(\\d+)\\)"));

        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            Spotlight::SetLight(light);
            Spotlight::SetBackgroundTone(tone);
            const QString resolved = Spotlight::ResolveStyleSheet(tokens);
            auto it = rgba_re.globalMatch(resolved);
            int count = 0;
            while (it.hasNext()) {
                const auto match = it.next();
                QCOMPARE(match.captured(4).toInt(), 255);
                ++count;
            }
            QCOMPARE(count, 7);
        }

        // Verify every rounded border rule in style.qss resolves to opaque or transparent.
        Spotlight::SetLight(false);
        Spotlight::SetBackgroundTone(0);
        const QString sheet = Spotlight::ResolveStyleSheet(LoadStyleSheet());
        QVERIFY(!sheet.isEmpty());
        const QRegularExpression block_re(QStringLiteral("\\{([^\\}]*)\\}"));
        const QRegularExpression border_rgba_re(
            QStringLiteral("border(?:-color)?\\s*:[^;]*rgba\\((\\d+),(\\d+),(\\d+),(\\d+)\\)"));
        auto block_it = block_re.globalMatch(sheet);
        while (block_it.hasNext()) {
            const QString body = block_it.next().captured(1);
            if (!body.contains(QStringLiteral("border-radius"))) {
                continue;
            }
            if (body.contains(QStringLiteral("border-radius: 0"))) {
                continue;
            }
            auto border_it = border_rgba_re.globalMatch(body);
            while (border_it.hasNext()) {
                const auto m = border_it.next();
                const int alpha = m.captured(4).toInt();
                QVERIFY2(alpha == 255 || alpha == 0,
                         qPrintable(QStringLiteral("Translucent rounded QSS border found: %1")
                                        .arg(m.captured(0))));
            }
        }
    }

    void MenuCornersHaveNoSeamSpikes() {
        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            ApplyTheme(light, tone);
            Spotlight::Menu menu;
            QVERIFY(menu.testAttribute(Qt::WA_TranslucentBackground));
            QVERIFY(menu.windowFlags().testFlag(Qt::FramelessWindowHint));
            QVERIFY(menu.windowFlags().testFlag(Qt::NoDropShadowWindowHint));

            menu.addAction(QStringLiteral("Play\tEnter"));
            menu.addAction(QStringLiteral("Settings\tCtrl+E"));
            menu.addSeparator();
            menu.addAction(QStringLiteral("Open Folder"));
            menu.resize(menu.sizeHint());
            menu.show();
            QApplication::processEvents();

            const QImage alpha_shot = RenderWidget(&menu, Qt::transparent);
            QCOMPARE(qAlpha(alpha_shot.pixel(0, 0)), 0);
            QCOMPARE(qAlpha(alpha_shot.pixel(alpha_shot.width() - 1, 0)), 0);

            const QColor backdrop = light ? QColor(0xe8, 0xe4, 0xee) : QColor(0x06, 0x06, 0x06);
            QImage composited(alpha_shot.size(), QImage::Format_ARGB32);
            composited.setDevicePixelRatio(alpha_shot.devicePixelRatioF());
            composited.fill(backdrop);
            {
                QPainter painter(&composited);
                painter.drawImage(0, 0, alpha_shot);
            }
            const double spike = MaxCornerArcSpike(composited, Spotlight::Radius::Panel, light);
            QVERIFY2(spike <= 1.0,
                     qPrintable(QStringLiteral("Menu corner spike %1 (light=%2 tone=%3)")
                                    .arg(spike)
                                    .arg(light)
                                    .arg(tone)));
            menu.hide();
        }
    }

    void LineEditCornersHaveNoSeamSpikes() {
        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            ApplyTheme(light, tone);
            QWidget host;
            host.resize(400, 100);
            QLineEdit edit(QStringLiteral("PlayerOne"), &host);
            edit.setGeometry(20, 20, 360, 42);
            host.show();
            host.setFocus();
            QApplication::processEvents();

            const QImage shot = RenderWidget(&edit, Spotlight::Color::DialogSolid());
            const double spike = MaxCornerArcSpike(shot, Spotlight::Radius::Field, light);
            QVERIFY2(spike <= 1.0,
                     qPrintable(QStringLiteral("LineEdit corner spike %1 (light=%2 tone=%3)")
                                    .arg(spike)
                                    .arg(light)
                                    .arg(tone)));
            host.hide();
        }
    }

    void ScrolledComboPopupCornersStayClean() {
        ApplyTheme(false, 0);
        QWidget host;
        host.resize(360, 120);
        QComboBox combo(&host);
        combo.setGeometry(20, 20, 300, 40);
        for (int i = 1; i <= 20; ++i) {
            combo.addItem(QStringLiteral("Synthetic Option %1").arg(i));
        }
        host.show();
        QApplication::processEvents();

        combo.showPopup();
        QApplication::processEvents();
        QWidget* popup = combo.view()->window();
        QVERIFY(popup != nullptr);
        QVERIFY(popup->testAttribute(Qt::WA_TranslucentBackground));

        QScrollBar* vbar = combo.view()->verticalScrollBar();
        QVERIFY(vbar != nullptr);
        QVERIFY(vbar->maximum() > 0);
        vbar->setValue(vbar->maximum() / 2);
        QApplication::processEvents();

        const QImage alpha_shot = RenderWidget(popup, Qt::transparent);
        QCOMPARE(qAlpha(alpha_shot.pixel(0, 0)), 0);
        QCOMPARE(qAlpha(alpha_shot.pixel(alpha_shot.width() - 1, 0)), 0);
        QCOMPARE(qAlpha(alpha_shot.pixel(alpha_shot.width() - 1, alpha_shot.height() - 1)), 0);

        QImage composited(alpha_shot.size(), QImage::Format_ARGB32);
        composited.setDevicePixelRatio(alpha_shot.devicePixelRatioF());
        composited.fill(QColor(0x06, 0x06, 0x06));
        {
            QPainter painter(&composited);
            painter.drawImage(0, 0, alpha_shot);
        }
        const double spike = MaxCornerArcSpike(composited, Spotlight::Radius::Tile, false);
        QVERIFY2(spike <= 1.0,
                 qPrintable(QStringLiteral("Combo popup corner spike %1").arg(spike)));

        combo.hidePopup();
        host.hide();
    }

    void LobbyRoomViewCornersScrollbarAndUnifiedSelection() {
        for (const auto& [light, tone] :
             {std::pair{false, 0}, std::pair{false, -25}, std::pair{true, 0}}) {
            ApplyTheme(light, tone);

            QWidget host;
            host.resize(700, 320);
            LobbyRoomView view(&host);
            view.setGeometry(10, 10, 676, 282);

            QStandardItemModel model(&view);
            model.setHorizontalHeaderLabels({
                QStringLiteral("Preferred Game"),
                QStringLiteral("Room Name"),
                QStringLiteral("Players"),
                QStringLiteral("Host"),
            });
            for (int i = 0; i < 20; ++i) {
                auto* game = new QStandardItem(QStringLiteral("Synthetic Game %1").arg(i + 1));
                auto* room = new QStandardItem(QStringLiteral("Synthetic Room %1").arg(i + 1));
                auto* players = new QStandardItem(QStringLiteral("%1 / 16").arg(i + 1));
                auto* host_name = new QStandardItem(QStringLiteral("Host%1").arg(i + 1));
                model.appendRow({game, room, players, host_name});
                game->appendRow(new QStandardItem(QStringLiteral("Synthetic room description")));
            }

            view.setModel(&model);
            view.header()->setStretchLastSection(false);
            view.header()->setSectionResizeMode(QHeaderView::Interactive);
            view.header()->setSectionResizeMode(1, QHeaderView::Stretch);
            view.header()->resizeSection(0, 220);
            view.header()->resizeSection(2, 74);
            view.header()->resizeSection(3, 110);
            view.setSelectionMode(QAbstractItemView::SingleSelection);
            view.setSelectionBehavior(QAbstractItemView::SelectRows);
            view.setSortingEnabled(true);
            for (int i = 0; i < model.rowCount(); ++i) {
                view.setFirstColumnSpanned(0, model.index(i, 0), true);
            }

            host.show();
            QApplication::processEvents();
            view.setCurrentIndex(model.index(0, 0));
            view.selectionModel()->select(
                model.index(0, 0), QItemSelectionModel::Select | QItemSelectionModel::Rows);
            QApplication::processEvents();

            // 1. Scrollbar stays below the header and clear of bottom rounded corners.
            QScrollBar* vbar = view.verticalScrollBar();
            QVERIFY(vbar != nullptr);
            QVERIFY(vbar->isVisible());
            QVERIFY(vbar->maximum() > 0);
            const QPoint vbar_top = vbar->mapTo(&view, QPoint(0, 0));
            const QPoint vbar_bottom = vbar->mapTo(&view, QPoint(0, vbar->height() - 1));
            QVERIFY2(vbar_top.y() >= view.header()->geometry().bottom() + 4,
                     qPrintable(QStringLiteral("vbar top %1 overlaps header bottom %2")
                                    .arg(vbar_top.y())
                                    .arg(view.header()->geometry().bottom())));
            QVERIFY2(vbar_bottom.y() <= view.height() - Spotlight::Radius::Inset,
                     qPrintable(QStringLiteral("vbar bottom %1 enters bottom corner (height=%2)")
                                    .arg(vbar_bottom.y())
                                    .arg(view.height())));

            // 2. Outer 18px rounded corners have no seam spikes.
            const QImage shot = RenderWidget(&view, Spotlight::Color::DialogSolid());
            const double spike = MaxCornerArcSpike(shot, Spotlight::Radius::Inset, light);
            QVERIFY2(spike <= 1.0,
                     qPrintable(QStringLiteral("LobbyRoomView corner spike %1 (light=%2 tone=%3)")
                                    .arg(spike)
                                    .arg(light)
                                    .arg(tone)));

            // 3. Selected row forms one continuous pill across the branch-to-column-0 boundary
            // (no V-notch cutout at the top of the selected row).
            const QRect row0_vp = view.visualRect(model.index(0, 0));
            const QPoint row0_top = view.viewport()->mapTo(&view, row0_vp.topLeft());
            const qreal dpr = shot.devicePixelRatioF();
            const int sample_y = qRound((row0_top.y() + 4) * dpr);
            const int branch_x = qRound((row0_top.x() - 1) * dpr);
            const int col0_x = qRound((row0_top.x() + 1) * dpr);
            const double lum_left = Luminance(shot.pixel(branch_x, sample_y));
            const double lum_right = Luminance(shot.pixel(col0_x, sample_y));
            QVERIFY2(std::abs(lum_left - lum_right) <= 2.0,
                     qPrintable(QStringLiteral("Selected row split seam at branch boundary: %1 vs %2")
                                    .arg(lum_left)
                                    .arg(lum_right)));

            // 4. Hovering an unselected row paints a continuous rounded pill and clears on leave.
            const QRect row1_vp = view.visualRect(model.index(1, 0));
            const QPoint row1_hover_vp = row1_vp.center();
            const QPoint row1_top = view.viewport()->mapTo(&view, row1_vp.topLeft());
            const int hover_y = qRound((row1_top.y() + 4) * dpr);
            const int hover_x = qRound((row1_top.x() + 1) * dpr);
            const double idle_lum = Luminance(shot.pixel(hover_x, hover_y));

            QHoverEvent hover_move(QEvent::HoverMove, QPointF(row1_hover_vp),
                                   QPointF(view.viewport()->mapToGlobal(row1_hover_vp)),
                                   QPointF(0, 0));
            QApplication::sendEvent(view.viewport(), &hover_move);
            QApplication::processEvents();
            const QImage hovered_shot = RenderWidget(&view, Spotlight::Color::DialogSolid());
            const double hover_branch_lum = Luminance(hovered_shot.pixel(branch_x, hover_y));
            const double hover_col0_lum = Luminance(hovered_shot.pixel(hover_x, hover_y));
            QVERIFY2(std::abs(hover_col0_lum - idle_lum) >= 5.0,
                     qPrintable(QStringLiteral("Row hover pill did not paint: idle=%1 hover=%2")
                                    .arg(idle_lum)
                                    .arg(hover_col0_lum)));
            QVERIFY2(std::abs(hover_branch_lum - hover_col0_lum) <= 2.0,
                     qPrintable(QStringLiteral("Hovered row split seam: %1 vs %2")
                                    .arg(hover_branch_lum)
                                    .arg(hover_col0_lum)));

            QHoverEvent hover_leave(QEvent::HoverLeave, QPointF(-1, -1), QPointF(-1, -1),
                                    QPointF(row1_hover_vp));
            QApplication::sendEvent(view.viewport(), &hover_leave);
            QApplication::processEvents();
            const QImage left_shot = RenderWidget(&view, Spotlight::Color::DialogSolid());
            QVERIFY2(std::abs(Luminance(left_shot.pixel(hover_x, hover_y)) - idle_lum) <= 1.0,
                     "Row hover pill did not clear on leave");

            // 5. Interactive expand/collapse, sort, and scroll remain functional.
            view.expand(model.index(0, 0));
            QApplication::processEvents();
            QVERIFY(view.isExpanded(model.index(0, 0)));
            view.collapse(model.index(0, 0));
            QApplication::processEvents();
            QVERIFY(!view.isExpanded(model.index(0, 0)));

            view.sortByColumn(1, Qt::DescendingOrder);
            QApplication::processEvents();
            vbar->setValue(vbar->maximum());
            QApplication::processEvents();
            QCOMPARE(vbar->value(), vbar->maximum());

            host.hide();
        }
    }

    void InGameMenuWindowSizeControls() {
        ApplyTheme(false, 0);

        QWidget host;
        host.resize(1280, 720);
        host.show();
        QApplication::processEvents();

        auto make_action = [&host](const QString& text, bool checkable = false) {
            auto* action = new QAction(text, &host);
            action->setCheckable(checkable);
            return action;
        };
        auto make_menu = [&host](const QString& title) {
            auto* menu = new QMenu(title, &host);
            return menu;
        };

        auto* window_size_menu = make_menu(QStringLiteral("&Reset Window Size"));
        auto* size_720 = make_action(QStringLiteral("Reset Window Size to &720p"));
        auto* size_900 = make_action(QStringLiteral("Reset Window Size to &900p"));
        auto* size_1080 = make_action(QStringLiteral("Reset Window Size to &1080p"));
        auto* size_1440 = make_action(QStringLiteral("Reset Window Size to &1440p"));
        window_size_menu->addActions({size_720, size_900, size_1080, size_1440});

        const QString preserve_tip = QStringLiteral(
            "Keep the saved window size instead of resizing automatically when a game starts.");
        auto* preserve = make_action(QStringLiteral("Preserve Window Size Across Sessions"), true);
        preserve->setToolTip(preserve_tip);
        int triggered_preset = 0;
        bool hidden_before_trigger = false;
        QWidget* menu_ptr = nullptr;
        connect(size_720, &QAction::triggered, &host, [&] { triggered_preset = 720; });
        connect(size_900, &QAction::triggered, &host, [&] { triggered_preset = 900; });
        connect(size_1080, &QAction::triggered, &host, [&] { triggered_preset = 1080; });
        connect(size_1440, &QAction::triggered, &host, [&] {
            hidden_before_trigger = menu_ptr != nullptr && !menu_ptr->isVisible();
            triggered_preset = 1440;
        });

        Spotlight::InGameMenu menu(
            {.pause = make_action(QStringLiteral("Pause")),
             .restart = make_action(QStringLiteral("Restart")),
             .stop = make_action(QStringLiteral("Stop")),
             .capture = make_action(QStringLiteral("Capture")),
             .fullscreen = make_action(QStringLiteral("Fullscreen")),
             .frame_gen = nullptr,
             .turbo = nullptr,
             .effects = nullptr,
             .controls = {.renderer = make_menu(QStringLiteral("Renderer")),
                          .filter = make_menu(QStringLiteral("Filter")),
                          .frame_gen = make_menu(QStringLiteral("Frame gen")),
                          .accuracy = make_menu(QStringLiteral("Accuracy")),
                          .anti_aliasing = make_menu(QStringLiteral("Anti-aliasing")),
                          .effects = nullptr,
                          .settings = make_action(QStringLiteral("Settings")),
                          .decrease_volume = make_action(QStringLiteral("Volume down")),
                          .increase_volume = make_action(QStringLiteral("Volume up")),
                          .mute = make_action(QStringLiteral("Mute"), true),
                          .reset_volume = make_action(QStringLiteral("Reset volume")),
                          .audio = make_menu(QStringLiteral("Audio")),
                          .speed = make_menu(QStringLiteral("Speed")),
                          .session = make_menu(QStringLiteral("Session")),
                          .rescan = make_action(QStringLiteral("Rescan library")),
                          .performance_overlay =
                              make_action(QStringLiteral("Performance overlay"), true),
                          .window_size = window_size_menu,
                          .preserve_window_size = preserve}},
            &host);
        menu_ptr = &menu;

        auto find_button = [&menu](const QString& accessible_name) -> QAbstractButton* {
            for (auto* button : menu.findChildren<QAbstractButton*>()) {
                if (button->accessibleName() == accessible_name && button->isVisible()) {
                    return button;
                }
            }
            return nullptr;
        };

        // Open menu and switch to More controls at both normal and narrow widths.
        for (const QSize size : {QSize(1280, 720), QSize(360, 640)}) {
            host.resize(size);
            QApplication::processEvents();
            menu.Open(&host, QKeySequence(), QPixmap(), QStringLiteral("Test Game"), {}, false);
            QApplication::processEvents();

            auto* more_button = find_button(QStringLiteral("More controls"));
            QVERIFY2(more_button != nullptr, "More controls button not found");
            more_button->click();
            QApplication::processEvents();

            for (const QString& label : {QStringLiteral("Reset Window Size to 720p"),
                                         QStringLiteral("Reset Window Size to 900p"),
                                         QStringLiteral("Reset Window Size to 1080p"),
                                         QStringLiteral("Reset Window Size to 1440p"),
                                         QStringLiteral("Preserve Window Size Across Sessions")}) {
                auto* row = find_button(label);
                QVERIFY2(row != nullptr, qPrintable(QStringLiteral("Missing row: ") + label));
                QVERIFY(row->isEnabled());
            }

            auto* scroll = menu.findChild<QScrollArea*>();
            QVERIFY(scroll != nullptr);
            QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);
            for (auto* row : menu.findChildren<QAbstractButton*>()) {
                if (row->isVisible() && scroll->widget()->isAncestorOf(row)) {
                    QVERIFY2(row->width() <= scroll->viewport()->width(),
                             qPrintable(QStringLiteral("Row overflows viewport: %1 (%2 > %3)")
                                            .arg(row->accessibleName())
                                            .arg(row->width())
                                            .arg(scroll->viewport()->width())));
                }
            }

            // MoreRow forwards QAction tooltips and resyncs when QAction::changed fires.
            auto* preserve_row =
                find_button(QStringLiteral("Preserve Window Size Across Sessions"));
            QVERIFY(preserve_row != nullptr);
            QCOMPARE(preserve_row->toolTip(), preserve_tip);
            const QString updated_tip = QStringLiteral("Updated tooltip text");
            preserve->setToolTip(updated_tip);
            QCOMPARE(preserve_row->toolTip(), updated_tip);
            preserve->setToolTip(preserve_tip);
            QCOMPARE(preserve_row->toolTip(), preserve_tip);

            // Toggling Preserve Window Size keeps InGameMenu open.
            const bool before = preserve->isChecked();
            preserve_row->click();
            QApplication::processEvents();
            QCOMPARE(preserve->isChecked(), !before);
            QVERIFY2(menu.isVisible(), "Preserve toggle should keep InGameMenu open");

            // Clicking a preset hides InGameMenu before triggering the action.
            triggered_preset = 0;
            hidden_before_trigger = false;
            auto* row_1440 = find_button(QStringLiteral("Reset Window Size to 1440p"));
            QVERIFY(row_1440 != nullptr);
            row_1440->click();
            QApplication::processEvents();
            QCOMPARE(triggered_preset, 1440);
            QVERIFY2(hidden_before_trigger,
                     "InGameMenu should hide before triggering window size preset");
            QVERIFY2(!menu.isVisible(), "Window size preset should close InGameMenu");
        }
        host.hide();
    }

    void PresetWindowSizeScalesToLogicalDipsAndClamps() {
        // dpr = 1.0: physical pixels map 1:1 to logical DIPs, plus logical chrome height.
        QCOMPARE(Spotlight::ComputePresetWindowSize(QSize(1280, 720), 1.0, 0), QSize(1280, 720));
        QCOMPARE(Spotlight::ComputePresetWindowSize(QSize(1920, 1080), 1.0, 76), QSize(1920, 1156));

        // dpr = 1.5 on a 2560x1440 physical display (1707x920 logical work area):
        // 1080p becomes 1280x720 logical render area (1920x1080 physical) without clamping.
        const QSize work_area_150(1707, 920);
        const QSize frame_margins(16, 39);
        const QSize size_1080_at_150 = Spotlight::ComputePresetWindowSize(
            QSize(1920, 1080), 1.5, 76, work_area_150, frame_margins);
        QCOMPARE(size_1080_at_150, QSize(1280, 796));

        // 1440p on the same 1707x920 logical work area clamps proportionally inside work area
        // and stays strictly larger than 1080p rather than collapsing to the same size.
        const QSize size_1440_at_150 = Spotlight::ComputePresetWindowSize(
            QSize(2560, 1440), 1.5, 76, work_area_150, frame_margins);
        QVERIFY(size_1440_at_150.width() + frame_margins.width() <= work_area_150.width());
        QVERIFY(size_1440_at_150.height() + frame_margins.height() <= work_area_150.height());
        QVERIFY(size_1440_at_150.width() > size_1080_at_150.width());
        QVERIFY(size_1440_at_150.height() > size_1080_at_150.height());
        const int clamped_render_h = size_1440_at_150.height() - 76;
        QVERIFY(std::abs(double(size_1440_at_150.width()) / clamped_render_h - 16.0 / 9.0) < 0.01);

        // dpr = 2.0: 1080p becomes 960x540 logical render area (+ 60 logical chrome = 960x600).
        QCOMPARE(Spotlight::ComputePresetWindowSize(QSize(1920, 1080), 2.0, 60), QSize(960, 600));
        QCOMPARE(Spotlight::ComputePresetWindowSize(QSize(2560, 1440), 2.0, 0), QSize(1280, 720));

        // Live QWidget physical render surface check under current QT_SCALE_FACTOR (1.0 and 1.5).
        QWidget surface;
        surface.show();
        QApplication::processEvents();
        const qreal active_dpr = surface.devicePixelRatioF();
        const QSize logical = Spotlight::ComputePresetWindowSize(QSize(1920, 1080), active_dpr, 0);
        surface.resize(logical);
        QApplication::processEvents();
        QCOMPARE(qRound(surface.width() * surface.devicePixelRatioF()), 1920);
        QCOMPARE(qRound(surface.height() * surface.devicePixelRatioF()), 1080);
        surface.hide();
    }

    void HighDprSeparateRenderWindowPresetsDoNotCollapseToMinimum() {
        const QSize raw_render_min(static_cast<int>(Layout::MinimumSize::Width),
                                   static_cast<int>(Layout::MinimumSize::Height));
        QCOMPARE(raw_render_min, QSize(640, 360));

        // Start a real top-level widget with EmuWindow's 640x360 min_client_area_size, then
        // apply separate-window preset minimum scaling at DPR = 3.0.
        QWidget render_window;
        render_window.setMinimumSize(raw_render_min);
        render_window.show();
        QApplication::processEvents();

        constexpr qreal dpr = 3.0;
        const QSize scaled_min = Spotlight::ComputePresetMinimumSize(raw_render_min, dpr);
        QCOMPARE(scaled_min, QSize(213, 120));
        QVERIFY(scaled_min.width() >= 160 && scaled_min.height() >= 90);
        render_window.setMinimumSize(scaled_min);

        auto apply_preset_at_dpr3 = [&](QSize physical_preset) {
            const QSize target = Spotlight::ComputePresetWindowSize(physical_preset, dpr, 0);
            render_window.resize(target);
            // Mirror KeepOnScreen's minimum-size expansion on the widget.
            const QSize kept = render_window.size().expandedTo(render_window.minimumSize());
            if (kept != render_window.size()) {
                render_window.resize(kept);
            }
            QApplication::processEvents();
            return render_window.size();
        };

        const QSize size_720 = apply_preset_at_dpr3(
            QSize(static_cast<int>(Layout::ScreenUndocked::Width),
                  static_cast<int>(Layout::ScreenUndocked::Height)));
        const QSize size_900 = apply_preset_at_dpr3(QSize(1600, 900));
        const QSize size_1080 = apply_preset_at_dpr3(
            QSize(static_cast<int>(Layout::ScreenDocked::Width),
                  static_cast<int>(Layout::ScreenDocked::Height)));
        const QSize size_1440 = apply_preset_at_dpr3(QSize(2560, 1440));

        QCOMPARE(size_720, QSize(427, 240));
        QCOMPARE(size_900, QSize(533, 300));
        QCOMPARE(size_1080, QSize(640, 360));
        QCOMPARE(size_1440, QSize(853, 480));

        QVERIFY(size_720.width() < size_900.width() && size_900.width() < size_1080.width() &&
                size_1080.width() < size_1440.width());
        QVERIFY(size_720.height() < size_900.height() && size_900.height() < size_1080.height() &&
                size_1080.height() < size_1440.height());

        QCOMPARE(qRound(size_720.height() * dpr), 720);
        QCOMPARE(qRound(size_900.height() * dpr), 900);
        QCOMPARE(qRound(size_1080.height() * dpr), 1080);
        QCOMPARE(qRound(size_1440.height() * dpr), 1440);

        // Also exercise the live QPA devicePixelRatioF() across all 4 presets.
        const qreal live_dpr = render_window.devicePixelRatioF();
        render_window.setMinimumSize(raw_render_min);
        render_window.setMinimumSize(Spotlight::ComputePresetMinimumSize(raw_render_min, live_dpr));
        int prev_h = 0;
        for (const QSize preset :
             {QSize(1280, 720), QSize(1600, 900), QSize(1920, 1080), QSize(2560, 1440)}) {
            const QSize target = Spotlight::ComputePresetWindowSize(preset, live_dpr, 0);
            render_window.resize(target);
            const QSize kept = render_window.size().expandedTo(render_window.minimumSize());
            if (kept != render_window.size()) {
                render_window.resize(kept);
            }
            QApplication::processEvents();
            QVERIFY(render_window.height() > prev_h);
            QCOMPARE(qRound(render_window.height() * live_dpr), preset.height());
            prev_h = render_window.height();
        }

        // Standalone DPR change (e.g. moving from a DPR 3 monitor to a DPR 1.5 or DPR 1 monitor)
        // refreshes the scaled minimum client area back up to 427x240 and 640x360, while an
        // embedded (!isWindow()) child widget keeps the raw 640x360 UI minimum.
        render_window.setMinimumSize(Spotlight::ComputePresetMinimumSize(raw_render_min, 3.0));
        QCOMPARE(render_window.minimumSize(), QSize(213, 120));
        render_window.setMinimumSize(Spotlight::ComputePresetMinimumSize(raw_render_min, 1.5));
        QCOMPARE(render_window.minimumSize(), QSize(427, 240));
        render_window.setMinimumSize(Spotlight::ComputePresetMinimumSize(raw_render_min, 1.0));
        QCOMPARE(render_window.minimumSize(), raw_render_min);

        QWidget host_window;
        QWidget embedded_child(&host_window);
        QVERIFY(!embedded_child.isWindow());
        embedded_child.setMinimumSize(embedded_child.isWindow()
                                          ? Spotlight::ComputePresetMinimumSize(raw_render_min, 3.0)
                                          : raw_render_min);
        QCOMPARE(embedded_child.minimumSize(), raw_render_min);
        render_window.hide();
    }

    void HighDprSingleWindowDisablesIncompatiblePresetsWithExplanation() {
        ApplyTheme(false, 0);

        const QSize raw_render_min(static_cast<int>(Layout::MinimumSize::Width),
                                   static_cast<int>(Layout::MinimumSize::Height));
        QCOMPARE(raw_render_min, QSize(640, 360));

        // Single-window mode keeps the 640x360 embedded logical minimum for Spotlight UI chrome.
        // At DPR 3, 720p (427x240) and 900p (533x300) fall below 640x360 and are incompatible,
        // while 1080p (640x360) and 1440p (853x480) meet the minimum and produce exact sizes.
        constexpr qreal dpr = 3.0;
        QVERIFY(!Spotlight::IsPresetCompatibleWithMinimumSize(QSize(1280, 720), dpr, raw_render_min));
        QVERIFY(!Spotlight::IsPresetCompatibleWithMinimumSize(QSize(1600, 900), dpr, raw_render_min));
        QVERIFY(Spotlight::IsPresetCompatibleWithMinimumSize(QSize(1920, 1080), dpr, raw_render_min));
        QVERIFY(Spotlight::IsPresetCompatibleWithMinimumSize(QSize(2560, 1440), dpr, raw_render_min));

        // Real single-window QWidget with embedded render child enforcing 640x360 + 76px chrome.
        constexpr int chrome_height = 76;
        QWidget single_window;
        auto* layout = new QVBoxLayout(&single_window);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        auto* top_chrome = new QWidget(&single_window);
        top_chrome->setFixedHeight(36);
        auto* embedded_render = new QWidget(&single_window);
        embedded_render->setMinimumSize(raw_render_min);
        auto* bottom_chrome = new QWidget(&single_window);
        bottom_chrome->setFixedHeight(40);
        layout->addWidget(top_chrome);
        layout->addWidget(embedded_render, 1);
        layout->addWidget(bottom_chrome);
        single_window.show();
        QApplication::processEvents();

        const QSize single_1080 =
            Spotlight::ComputePresetWindowSize(QSize(1920, 1080), dpr, chrome_height);
        QCOMPARE(single_1080, QSize(640, 436));
        single_window.resize(single_1080);
        QApplication::processEvents();
        QCOMPARE(embedded_render->size(), QSize(640, 360));
        QCOMPARE(qRound(embedded_render->width() * dpr), 1920);
        QCOMPARE(qRound(embedded_render->height() * dpr), 1080);

        const QSize single_1440 =
            Spotlight::ComputePresetWindowSize(QSize(2560, 1440), dpr, chrome_height);
        QCOMPARE(single_1440, QSize(853, 556));
        single_window.resize(single_1440);
        QApplication::processEvents();
        QCOMPARE(embedded_render->size(), QSize(853, 480));
        QCOMPARE(qRound(embedded_render->height() * dpr), 1440);

        // Verify InGameMenu MoreRow syncs disabled state + explanatory tooltip via aboutToShow
        // and QAction::changed, and restores enabled state + empty tooltip when DPR/mode allows.
        auto make_action = [&single_window](const QString& text, bool checkable = false) {
            auto* action = new QAction(text, &single_window);
            action->setCheckable(checkable);
            return action;
        };
        auto make_menu = [&single_window](const QString& title) {
            return new QMenu(title, &single_window);
        };

        auto* window_size_menu = make_menu(QStringLiteral("&Reset Window Size"));
        auto* size_720 = make_action(QStringLiteral("Reset Window Size to &720p"));
        auto* size_900 = make_action(QStringLiteral("Reset Window Size to &900p"));
        auto* size_1080 = make_action(QStringLiteral("Reset Window Size to &1080p"));
        auto* size_1440 = make_action(QStringLiteral("Reset Window Size to &1440p"));
        window_size_menu->addActions({size_720, size_900, size_1080, size_1440});

        qreal active_test_dpr = 3.0;
        const QString explanation = QStringLiteral(
            "Unavailable at 300% display scale in Single Window Mode because the window cannot "
            "shrink below 640×360 logical pixels.");
        auto sync_preset_actions = [&] {
            for (const auto& [action, preset] :
                 {std::pair{size_720, QSize(1280, 720)}, std::pair{size_900, QSize(1600, 900)},
                  std::pair{size_1080, QSize(1920, 1080)}, std::pair{size_1440, QSize(2560, 1440)}}) {
                const bool ok = Spotlight::IsPresetCompatibleWithMinimumSize(
                    preset, active_test_dpr, raw_render_min);
                action->setEnabled(ok);
                action->setToolTip(ok ? QString{} : explanation);
            }
        };
        connect(window_size_menu, &QMenu::aboutToShow, &single_window, sync_preset_actions);

        int triggered_preset = 0;
        connect(size_720, &QAction::triggered, &single_window, [&] { triggered_preset = 720; });
        connect(size_1080, &QAction::triggered, &single_window, [&] { triggered_preset = 1080; });

        Spotlight::InGameMenu menu(
            {.pause = make_action(QStringLiteral("Pause")),
             .restart = make_action(QStringLiteral("Restart")),
             .stop = make_action(QStringLiteral("Stop")),
             .capture = make_action(QStringLiteral("Capture")),
             .fullscreen = make_action(QStringLiteral("Fullscreen")),
             .frame_gen = nullptr,
             .turbo = nullptr,
             .effects = nullptr,
             .controls = {.renderer = make_menu(QStringLiteral("Renderer")),
                          .filter = make_menu(QStringLiteral("Filter")),
                          .frame_gen = make_menu(QStringLiteral("Frame gen")),
                          .accuracy = make_menu(QStringLiteral("Accuracy")),
                          .anti_aliasing = make_menu(QStringLiteral("Anti-aliasing")),
                          .effects = nullptr,
                          .settings = make_action(QStringLiteral("Settings")),
                          .decrease_volume = make_action(QStringLiteral("Volume down")),
                          .increase_volume = make_action(QStringLiteral("Volume up")),
                          .mute = make_action(QStringLiteral("Mute"), true),
                          .reset_volume = make_action(QStringLiteral("Reset volume")),
                          .audio = make_menu(QStringLiteral("Audio")),
                          .speed = make_menu(QStringLiteral("Speed")),
                          .session = make_menu(QStringLiteral("Session")),
                          .rescan = make_action(QStringLiteral("Rescan library")),
                          .performance_overlay =
                              make_action(QStringLiteral("Performance overlay"), true),
                          .window_size = window_size_menu,
                          .preserve_window_size =
                              make_action(QStringLiteral("Preserve Window Size Across Sessions"),
                                          true)}},
            &single_window);

        auto find_button = [&menu](const QString& accessible_name) -> QAbstractButton* {
            for (auto* button : menu.findChildren<QAbstractButton*>()) {
                if (button->accessibleName() == accessible_name && button->isVisible()) {
                    return button;
                }
            }
            return nullptr;
        };

        menu.Open(&single_window, QKeySequence(), QPixmap(), QStringLiteral("Test Game"), {}, false);
        QApplication::processEvents();
        auto* more_button = find_button(QStringLiteral("More controls"));
        QVERIFY(more_button != nullptr);
        more_button->click();
        QApplication::processEvents();

        auto* row_720 = find_button(QStringLiteral("Reset Window Size to 720p"));
        auto* row_900 = find_button(QStringLiteral("Reset Window Size to 900p"));
        auto* row_1080 = find_button(QStringLiteral("Reset Window Size to 1080p"));
        auto* row_1440 = find_button(QStringLiteral("Reset Window Size to 1440p"));
        QVERIFY(row_720 && row_900 && row_1080 && row_1440);

        QVERIFY(!row_720->isEnabled());
        QVERIFY(!row_900->isEnabled());
        QCOMPARE(row_720->toolTip(), explanation);
        QCOMPARE(row_900->toolTip(), explanation);
        QVERIFY(row_1080->isEnabled());
        QVERIFY(row_1440->isEnabled());
        QVERIFY(row_1080->toolTip().isEmpty());
        QVERIFY(row_1440->toolTip().isEmpty());

        // Clicking a disabled preset is a no-op and does not dismiss InGameMenu.
        row_720->click();
        QApplication::processEvents();
        QCOMPARE(triggered_preset, 0);
        QVERIFY(menu.isVisible());

        // Moving to DPR 1.0 re-enables 720p and 900p and clears their disabled explanation.
        active_test_dpr = 1.0;
        sync_preset_actions();
        QVERIFY(row_720->isEnabled());
        QVERIFY(row_900->isEnabled());
        QVERIFY(row_720->toolTip().isEmpty());
        QVERIFY(row_900->toolTip().isEmpty());

        row_1080->click();
        QApplication::processEvents();
        QCOMPARE(triggered_preset, 1080);
        QVERIFY(!menu.isVisible());

        // Also verify Big Picture mode MoreRow sizing and focus-skipping of disabled presets.
        const auto restore_bp = qScopeGuard(
            [prev = Spotlight::IsBigPictureActive()] { Spotlight::SetBigPictureActive(prev); });
        Spotlight::SetBigPictureActive(true);
        active_test_dpr = 3.0;
        triggered_preset = 0;

        menu.Open(&single_window, QKeySequence(), QPixmap(), QStringLiteral("Test Game"), {}, false);
        QApplication::processEvents();
        more_button = find_button(QStringLiteral("More controls"));
        QVERIFY(more_button != nullptr);
        more_button->click();
        QApplication::processEvents();

        row_720 = find_button(QStringLiteral("Reset Window Size to 720p"));
        row_900 = find_button(QStringLiteral("Reset Window Size to 900p"));
        row_1080 = find_button(QStringLiteral("Reset Window Size to 1080p"));
        row_1440 = find_button(QStringLiteral("Reset Window Size to 1440p"));
        QVERIFY(row_720 && row_900 && row_1080 && row_1440);
        QVERIFY(!row_720->isEnabled());
        QVERIFY(!row_900->isEnabled());
        QVERIFY(row_1080->isEnabled());
        QVERIFY(row_1440->isEnabled());
        QVERIFY(row_1080->height() >= 35);

        // Tab / controller focus chain skips disabled 720p & 900p rows and lands on 1080p -> 1440p.
        row_1080->setFocus(Qt::TabFocusReason);
        QCOMPARE(menu.focusWidget(), row_1080);
        QTest::keyClick(&menu, Qt::Key_Tab);
        QCOMPARE(menu.focusWidget(), row_1440);
        QTest::keyClick(&menu, Qt::Key_Backtab);
        QCOMPARE(menu.focusWidget(), row_1080);

        menu.hide();
        single_window.hide();
    }

    void FullscreenExitPresetRefitsOnceDelayedOpenboxFrameMarginsArrive() {
        ApplyTheme(false, 0);

        const QSize raw_render_min(static_cast<int>(Layout::MinimumSize::Width),
                                   static_cast<int>(Layout::MinimumSize::Height));
        const QMargins openbox_margins(1, 22, 1, 5);

        // 1) 100% scaling (1920x1080 display), Single Window Mode OFF:
        // Exiting fullscreen sees zero frame margins on the immediate resize (1920x1080 at (0, 0)),
        // then Openbox adds (1, 22, 1, 5) borders asynchronously (1922x1107 at (-1, -22)).
        // PresetWindowFitter must re-fit once to 1874x1080 at (0, 0) without a second click and
        // without oscillating.
        {
            QWidget render_window;
            render_window.setGeometry(0, 0, 1920, 1080);
            render_window.setMinimumSize(raw_render_min);
            render_window.show();
            QApplication::processEvents();

            QMargins simulated_margins(0, 0, 0, 0);
            const QRect avail_100(0, 0, 1920, 1080);

            Spotlight::PresetWindowFitter fitter;
            fitter.SetSettleTimeoutMsForTesting(200, 10);
            fitter.SetFrameMarginsReaderForTesting(
                [&simulated_margins](const QWidget*) { return simulated_margins; });
            fitter.SetAvailableGeometryReaderForTesting(
                [&avail_100](const QWidget*, const QScreen*) { return avail_100; });
            fitter.SetDprReaderForTesting([](const QWidget*, const QScreen*) { return 1.0; });

            fitter.Apply(
                &render_window,
                {
                    .physical_render_size = QSize(1920, 1080),
                    .before_resize =
                        [&render_window, raw_render_min](qreal dpr) {
                            render_window.setMinimumSize(
                                Spotlight::ComputePresetMinimumSize(raw_render_min, dpr));
                        },
                    .await_frame_margins = true,
                });

            QCOMPARE(fitter.AppliedCount(), 1);
            QVERIFY(fitter.IsPending());
            QCOMPARE(render_window.size(), QSize(1920, 1080));
            QCOMPARE(fitter.EffectiveFrameGeometry(&render_window), QRect(0, 0, 1920, 1080));

            // Window manager adds borders without moving client (0, 0): frame becomes (-1, -22, 1922, 1107).
            simulated_margins = openbox_margins;
            QCOMPARE(fitter.EffectiveFrameGeometry(&render_window), QRect(-1, -22, 1922, 1107));

            QTRY_VERIFY_WITH_TIMEOUT(!fitter.IsPending(), 500);
            QCOMPARE(fitter.AppliedCount(), 2);
            QCOMPARE(render_window.size(), QSize(1872, 1053));
            const QRect settled_frame = fitter.EffectiveFrameGeometry(&render_window);
            QCOMPARE(settled_frame, QRect(0, 0, 1874, 1080));
            QVERIFY(settled_frame.top() >= avail_100.top());
            QVERIFY(avail_100.contains(settled_frame));

            // Once settled, subsequent manual user moves/resizes do not trigger further re-fits.
            render_window.move(40, 50);
            render_window.resize(1280, 720);
            QTest::qWait(40);
            QCOMPARE(fitter.AppliedCount(), 2);
            QCOMPARE(render_window.size(), QSize(1280, 720));
            render_window.hide();
        }

        // 2) 150% scaling (1920x1080 physical -> 1280x720 logical display), Single Window Mode OFF:
        // Delayed Openbox frame margins also re-fit 1080p within 1280x720 and keep title bar onscreen.
        {
            QWidget render_window;
            render_window.setGeometry(0, 0, 1280, 720);
            render_window.setMinimumSize(Spotlight::ComputePresetMinimumSize(raw_render_min, 1.5));
            render_window.show();
            QApplication::processEvents();

            QMargins simulated_margins(0, 0, 0, 0);
            const QRect avail_150(0, 0, 1280, 720);

            Spotlight::PresetWindowFitter fitter;
            fitter.SetSettleTimeoutMsForTesting(200, 10);
            fitter.SetFrameMarginsReaderForTesting(
                [&simulated_margins](const QWidget*) { return simulated_margins; });
            fitter.SetAvailableGeometryReaderForTesting(
                [&avail_150](const QWidget*, const QScreen*) { return avail_150; });
            fitter.SetDprReaderForTesting([](const QWidget*, const QScreen*) { return 1.5; });

            fitter.Apply(
                &render_window,
                {
                    .physical_render_size = QSize(1920, 1080),
                    .before_resize =
                        [&render_window, raw_render_min](qreal dpr) {
                            render_window.setMinimumSize(
                                Spotlight::ComputePresetMinimumSize(raw_render_min, dpr));
                        },
                    .await_frame_margins = true,
                });

            QCOMPARE(fitter.AppliedCount(), 1);
            QVERIFY(fitter.IsPending());
            QCOMPARE(render_window.size(), QSize(1280, 720));

            simulated_margins = openbox_margins;
            QCOMPARE(fitter.EffectiveFrameGeometry(&render_window), QRect(-1, -22, 1282, 747));
            // Also emit a window move/resize notification as X11 ConfigureNotify may deliver.
            render_window.move(0, 0);

            QTRY_VERIFY_WITH_TIMEOUT(!fitter.IsPending(), 500);
            QCOMPARE(fitter.AppliedCount(), 2);
            const QRect settled_frame = fitter.EffectiveFrameGeometry(&render_window);
            QCOMPARE(settled_frame, QRect(0, 0, 1234, 720));
            QVERIFY(settled_frame.top() >= avail_150.top());
            QVERIFY(avail_150.contains(settled_frame));
            render_window.hide();
        }

        // 3) Single Window Mode ON with native WM borders + 76px logical Spotlight chrome:
        {
            QWidget main_window;
            main_window.setGeometry(0, 0, 1920, 1080);
            main_window.setMinimumSize(raw_render_min);
            main_window.show();
            QApplication::processEvents();

            QMargins simulated_margins(0, 0, 0, 0);
            const QRect avail_100(0, 24, 1920, 1056);

            Spotlight::PresetWindowFitter fitter;
            fitter.SetSettleTimeoutMsForTesting(200, 10);
            fitter.SetFrameMarginsReaderForTesting(
                [&simulated_margins](const QWidget*) { return simulated_margins; });
            fitter.SetAvailableGeometryReaderForTesting(
                [&avail_100](const QWidget*, const QScreen*) { return avail_100; });
            fitter.SetDprReaderForTesting([](const QWidget*, const QScreen*) { return 1.0; });

            fitter.Apply(
                &main_window,
                {
                    .physical_render_size = QSize(1920, 1080),
                    .extra_height_provider = [] { return 76; },
                    .await_frame_margins = true,
                });

            QCOMPARE(fitter.AppliedCount(), 1);
            QVERIFY(fitter.IsPending());

            simulated_margins = openbox_margins;
            QTRY_VERIFY_WITH_TIMEOUT(!fitter.IsPending(), 500);
            QCOMPARE(fitter.AppliedCount(), 2);
            const QRect settled_frame = fitter.EffectiveFrameGeometry(&main_window);
            QVERIFY(settled_frame.top() >= avail_100.top());
            QVERIFY(settled_frame.left() >= avail_100.left());
            QVERIFY(settled_frame.width() <= avail_100.width());
            QVERIFY(settled_frame.height() <= avail_100.height());
            main_window.hide();
        }
    }

    void BorderlessAndNormalWindowPresetResizesDoNotLeakOrRefire() {
        ApplyTheme(false, 0);

        QWidget window;
        window.setGeometry(80, 60, 1280, 720);
        window.show();
        QApplication::processEvents();

        const QRect avail(0, 0, 1920, 1080);
        QMargins simulated_margins(1, 22, 1, 5);

        Spotlight::PresetWindowFitter fitter;
        fitter.SetSettleTimeoutMsForTesting(60, 10);
        fitter.SetFrameMarginsReaderForTesting(
            [&simulated_margins](const QWidget*) { return simulated_margins; });
        fitter.SetAvailableGeometryReaderForTesting(
            [&avail](const QWidget*, const QScreen*) { return avail; });
        fitter.SetDprReaderForTesting([](const QWidget*, const QScreen*) { return 1.0; });

        // Normal non-fullscreen resize (await_frame_margins = false) finishes immediately with no
        // active watch or timer.
        fitter.Apply(&window,
                     {
                         .physical_render_size = QSize(1280, 720),
                         .await_frame_margins = false,
                     });
        QCOMPARE(fitter.AppliedCount(), 1);
        QVERIFY(!fitter.IsPending());
        QCOMPARE(window.size(), QSize(1280, 720));

        // Even moving the simulated outer frame offscreen (-1, -22) and resizing manually does not
        // re-fire once the non-fullscreen preset apply has completed.
        window.move(0, 0);
        window.resize(1000, 600);
        QTest::qWait(40);
        QCOMPARE(fitter.AppliedCount(), 1);
        QCOMPARE(window.size(), QSize(1000, 600));
        QCOMPARE(fitter.EffectiveFrameGeometry(&window), QRect(-1, -22, 1002, 627));

        // Borderless WM fullscreen exit (margins start at (0,0,0,0) and permanently remain zero):
        // bounded timeout expires cleanly without re-firing or interfering with subsequent moves.
        simulated_margins = QMargins(0, 0, 0, 0);
        window.move(0, 0);
        window.resize(1920, 1080);
        fitter.Apply(&window,
                     {
                         .physical_render_size = QSize(1920, 1080),
                         .await_frame_margins = true,
                     });
        QCOMPARE(fitter.AppliedCount(), 1);
        QVERIFY(fitter.IsPending());

        QTRY_VERIFY_WITH_TIMEOUT(!fitter.IsPending(), 400);
        QCOMPARE(fitter.AppliedCount(), 1);

        window.move(25, 35);
        window.resize(900, 500);
        QTest::qWait(40);
        QCOMPARE(fitter.AppliedCount(), 1);
        QCOMPARE(window.pos(), QPoint(25, 35));
        QCOMPARE(window.size(), QSize(900, 500));
        window.hide();

        // Also exercise the unhooked production code path (frame_margins_reader == nullptr) across
        // a real QOffscreenWindow showFullScreen() -> showNormal() transition under active QPA DPR.
        QWidget live_window;
        live_window.showFullScreen();
        QApplication::processEvents();
        live_window.showNormal();
        Spotlight::PresetWindowFitter live_fitter;
        live_fitter.SetSettleTimeoutMsForTesting(120, 10);
        live_fitter.Apply(&live_window,
                          {
                              .physical_render_size = QSize(1280, 720),
                              .await_frame_margins = true,
                          });
        QTRY_VERIFY_WITH_TIMEOUT(!live_fitter.IsPending(), 500);
        if (const QScreen* screen = live_window.screen()) {
            const QRect avail_live = screen->availableGeometry();
            const QRect frame_live = live_fitter.EffectiveFrameGeometry(&live_window);
            QVERIFY(frame_live.top() >= avail_live.top());
            QVERIFY(frame_live.left() >= avail_live.left());
        }
        live_window.hide();
    }
};

QTEST_MAIN(SpotlightSurfacesTest)
#include "spotlight_surfaces.moc"
