// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <vector>
#include <QKeySequence>
#include <QMargins>
#include <QPixmap>
#include <QPointer>
#include <QTimer>
#include <QWidget>

class QAbstractSlider;
class QAction;
class QLabel;
class QMenu;
class QScreen;
class QScrollArea;
class QWindow;

namespace Spotlight {

class BigPictureCueBar;
class GameArt;
class SegmentedControl;
class ValueButton;
class VolumeControl;

/// Converts a physical-pixel render preset (e.g. 1920x1080) to logical DIPs for
/// `device_pixel_ratio`, adds logical window chrome `extra_height`, and scales the render area
/// down proportionally if the window frame (`frame_margins`) would exceed `available_size`.
QSize ComputePresetWindowSize(QSize physical_render_size, qreal device_pixel_ratio,
                              int extra_height = 0, QSize available_size = {},
                              QSize frame_margins = {});

/// Scales a physical client-area minimum (e.g. Layout::MinimumSize 640x360) into logical DIPs
/// for a standalone render window at `device_pixel_ratio`, keeping a usable logical floor.
QSize ComputePresetMinimumSize(QSize physical_min_size, qreal device_pixel_ratio,
                               QSize logical_floor = {160, 90});

/// Returns whether `physical_render_size` at `device_pixel_ratio` reaches
/// `logical_render_minimum` in logical DIPs without being clamped up by the widget minimum.
bool IsPresetCompatibleWithMinimumSize(QSize physical_render_size, qreal device_pixel_ratio,
                                       QSize logical_render_minimum);

/// Fits a top-level window to a physical-pixel render preset within its screen's available work
/// area, and re-applies the fit once asynchronous window-manager frame decorations arrive after
/// exiting fullscreen or maximized state (e.g. X11/Openbox updating _NET_FRAME_EXTENTS after
/// showNormal()).
class PresetWindowFitter final : public QObject {
    Q_OBJECT

public:
    struct Request {
        QSize physical_render_size;
        int extra_height = 0;
        std::function<int()> extra_height_provider{};
        std::function<void(qreal)> before_resize{};
        QScreen* preferred_screen = nullptr;
        bool center_on_screen = false;
        bool await_frame_margins = false;
    };

    using FrameMarginsReader = std::function<QMargins(const QWidget*)>;
    using AvailableGeometryReader = std::function<QRect(const QWidget*, const QScreen*)>;
    using DprReader = std::function<qreal(const QWidget*, const QScreen*)>;

    explicit PresetWindowFitter(QObject* parent = nullptr);
    ~PresetWindowFitter() override;

    void Apply(QWidget* target, const Request& request);
    void Cancel();

    [[nodiscard]] bool IsPending() const noexcept {
        return pending_target != nullptr;
    }

    [[nodiscard]] int AppliedCount() const noexcept {
        return applied_count;
    }

    [[nodiscard]] QMargins EffectiveFrameMargins(const QWidget* window) const;
    [[nodiscard]] QRect EffectiveFrameGeometry(const QWidget* window) const;

    void SetFrameMarginsReaderForTesting(FrameMarginsReader reader);
    void SetAvailableGeometryReaderForTesting(AvailableGeometryReader reader);
    void SetDprReaderForTesting(DprReader reader);
    void SetSettleTimeoutMsForTesting(int timeout_ms, int poll_ms = 16);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void ApplyOnce(bool allow_center);
    void CheckPending(bool from_poll_timer);

    QPointer<QWidget> pending_target;
    QPointer<QWindow> pending_window_handle;
    QPointer<QScreen> pending_preferred_screen;
    Request pending_request{};
    QMargins last_applied_margins{};
    int refit_count = 0;
    int applied_count = 0;
    bool settled_nonzero_margins = false;
    bool applying = false;
    int settle_timeout_ms = 500;
    int poll_interval_ms = 16;
    QTimer check_timer;
    QTimer poll_timer;
    QTimer timeout_timer;
    FrameMarginsReader frame_margins_reader;
    AvailableGeometryReader available_geometry_reader;
    DprReader dpr_reader;
};

/// The menus behind the in-game dropdowns; each choice applies at once, as in the View menu.
struct InGameControls {
    QMenu* renderer;
    QMenu* filter;
    QMenu* frame_gen;
    QMenu* accuracy;
    QMenu* anti_aliasing;
    /// Null in builds without post-processing.
    QMenu* effects;
    QAction* settings;
    QAction* decrease_volume;
    QAction* increase_volume;
    QAction* mute;
    QAction* reset_volume;
    QMenu* audio;
    QMenu* speed;
    QMenu* session;
    QAction* rescan;
    QAction* performance_overlay;
    QAction* flyhigh_settings = nullptr;
    QAction* amiibo = nullptr;
    QAction* report_bug = nullptr;
    QAction* tas_record = nullptr;
    QMenu* window_size = nullptr;
    QAction* preserve_window_size = nullptr;
};

/// What the in-game panels show, refreshed by MainWindow.
struct InGameSummary {
    QString renderer;
    QString resolution;
    QString filter;
    QString frame_gen;
    QString accuracy;
    QString anti_aliasing;
    QString effects;
    /// 0 Auto, 1 Low, 2 Mid, 3 High; -1 when the values match no preset.
    int preset = -1;
    bool preset_global = true;
};

/// The head of the Audio quick controls menu: a caption, the volume slider and its value.
class VolumeBlock final : public QWidget {
public:
    explicit VolumeBlock(QWidget* parent);
    QAbstractSlider* Track() const;
    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent*) override;

private:
    QAbstractSlider* track;
};

class InGameMenu final : public QWidget {
    Q_OBJECT

public:
    struct Actions {
        QAction* pause;
        QAction* restart;
        QAction* stop;
        QAction* capture;
        QAction* fullscreen;
        QAction* frame_gen;
        QAction* turbo;
        QAction* effects;
        InGameControls controls;
    };

    explicit InGameMenu(const Actions& actions, QWidget* parent);
    void Open(QWidget* anchor, const QKeySequence& shortcut, const QPixmap& icon,
              const QString& title, const QString& play_time, bool paused);
    void SetSummary(const InGameSummary& summary);
    void SetConsoleMode(bool docked);
    void SetVolume(int volume, bool muted);

signals:
    void Dismissed();
    void DockedChanged(bool docked);
    void VolumeChanged(int volume);
    void ExitBigPictureRequested();
    void LayoutChanged(qreal scale);

protected:
    void paintEvent(QPaintEvent*) override;
    void hideEvent(QHideEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    bool event(QEvent* event) override;

private:
    bool IsCloseKey(const QKeyEvent& event) const;
    QAction* ActionForKey(const QKeyEvent& event) const;
    void ShowMoreControls(bool show);
    void BuildMoreControls();
    void OpenChoices(QMenu* menu, ValueButton* button);
    void CloseChoices();
    void UpdateCues();

    QKeySequence menu_shortcut;
    std::array<QAction*, 6> popup_actions;
    QWidget* close_hint;
    GameArt* art;
    QWidget* panel;
    QScrollArea* scroll;
    QWidget* pages;
    QWidget* content;
    QWidget* more_entry;
    QWidget* more_page = nullptr;
    QWidget* more_back = nullptr;
    QWidget* choices = nullptr;
    ValueButton* choice_origin = nullptr;
    std::vector<QWidget*> more_rows;
    ValueButton* more_accuracy = nullptr;
    ValueButton* more_anti_aliasing = nullptr;
    InGameControls controls;
    InGameSummary summary;
    qreal menu_scale = 1.0;
    int panel_limit = 0;
    QLabel* title;
    QLabel* play_time;
    QWidget* pause_tile;
    QLabel* preset_note;
    SegmentedControl* preset;
    ValueButton* resolution;
    ValueButton* frame_gen;
    SegmentedControl* console_mode;
    VolumeControl* volume;
    QWidget* exit_big_picture_row = nullptr;
    BigPictureCueBar* cue_bar = nullptr;
};

} // namespace Spotlight
