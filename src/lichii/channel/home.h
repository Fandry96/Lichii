// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QList>
#include <QPixmap>
#include <QPoint>
#include <QPointer>
#include <QRegion>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

#include "common/common_types.h"
#include "common/settings_input.h"
#include "lichii/channel/grid_math.h"

class ControllerNavigation;
class GameList;
class QMenu;

namespace Core::HID {
class HIDCore;
}
namespace InputCommon {
class InputSubsystem;
}
namespace PlayTime {
class PlayTimeManager;
}
namespace Spotlight {
class WindowDragBar;
}

namespace Channel {

class Banner;
class ControllersPage;
class Intro;
class UsersPage;
class MultiplayerPanel;

// One game as the Channel home shows it, copied from the game list model.
struct Tile {
    QString path;
    u64 program_id = 0;
    QString title;
    QPixmap icon;
    bool has_icon = false;
    // The suspended game's own tile, for a game the library doesn't list (opened from a file).
    bool outside_library = false;
    QString version;
};

// A short TV-style effect on one tile. Every 22 seconds one tile on the page, picked at random,
// acts up.
struct TileEffect {
    enum class Kind { None, Wobble, Glitch, Static, Roll, PowerCycle };
    Kind kind = Kind::None;
    qint64 start = 0;
    qint64 duration = 0;
};

// The Channel home screen: a header with the Lichii name and a Discord button, a paged grid of
// game tiles with arrows to scroll, and a bar of options below.
class Home final : public QWidget {
    Q_OBJECT

public:
    Home(GameList* games, const PlayTime::PlayTimeManager& playtime, Core::HID::HIDCore& hid_core,
         QWidget* parent);
    ~Home() override;

    // Controller buttons drive the page only while this returns true (no game in front).
    void SetInputAllowed(std::function<bool()> allowed);
    // What the pointer layer knows, for keys a controller sends.
    struct PointerHooks {
        // Where player 1's pointer is on screen while it shows; empty otherwise.
        std::function<std::optional<QPoint>()> player_one_at;
        // The player a key the layer is sending belongs to; -1 for any other key.
        std::function<int()> key_player;
        // Clicks under player 1's pointer, as the pointer itself would.
        std::function<void()> player_one_click;
    };
    void SetPointerHooks(PointerHooks hooks);
    // Lets the Controllers page read controllers that press a button to join, and rumble them.
    void SetInputSubsystem(InputCommon::InputSubsystem* input) {
        input_subsystem = input;
    }

    // The game being played or suspended: always the first tile.
    void SetCurrentGame(const QString& path);
    // Orders the tiles again, for example after the order setting changed.
    void Refresh();
    // The suspended game, shown with a badge and its paused frame; an empty path for none. Its
    // title, program id and icon make its tile when the library doesn't list it, so it can still
    // be resumed or closed here.
    void SetSuspended(const Tile& game, const QImage& frame);
    const QString& SuspendedPath() const {
        return suspended_path;
    }

    // Opens the banner of the game at path, for example after the Home menu.
    void ShowBanner(const QString& path);
    void CloseBanner();
    void ShowControllers();
    void ShowMultiplayer(QMenu* menu);
    // The user picker, from the user button at the top left.
    void ShowUsers();
    // Whether players and users may be changed now: no game is open, in front of the home (in a
    // window of its own) or suspended.
    void SetControllersEditable(bool editable);
    // A game is running or paused in front of the home: its music stays off meanwhile.
    void SetGameInFront(bool in_front);

    enum class BarButton { Settings, Controllers, AddFolder, Multiplayer, Count };
    enum class Zone { Top, Grid, LeftArrow, RightArrow, Bar };

signals:
    void LaunchRequested(const QString& path, u64 program_id);
    void ResumeRequested();
    void CloseSuspendedRequested();
    void PerGameSettingsRequested(u64 program_id, const std::string& path);
    void SettingsRequested();
    void ButtonMappingRequested();
    void ControllersChanged();
    // The current user, or a user's picture or name, changed.
    void UsersChanged();
    // The player rearranged the tiles (the order setting changed with it).
    void OrderChanged();
    void AddFolderRequested();
    void MultiplayerRequested();
    void DiscordRequested();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;

private:
    void Rebuild();
    void ScheduleRebuild();
    Grid::Shape Shape() const;
    QRectF GridArea() const;
    QRectF BarArea() const;
    QRectF TileRect(int slot) const;
    QRectF BarButtonRect(int button) const;
    QRectF ArrowRect(bool left) const;
    QRectF DiscordRect() const;
    QRectF UserRect() const;
    QRectF UserNameRect() const;
    QRectF OnlineRect() const;
    QRectF LogoRect() const;
    // The logo startup animation, once per start of Lichii (Settings > Startup animation).
    void StartIntro();
    // Plays the music of the game whose tile or banner is chosen, if it has one.
    void PlayChosenMusic();

    // Rearranging. Holding a tile (A, Enter or the mouse) makes every tile shake; the held tile
    // is picked up and moves with the d-pad or the mouse. The first tile stays where it is.
    enum class HoldSource { None, Key, Pad, Mouse };
    void StartHold(int tile, HoldSource source);
    // The press ended before it counted as a hold: an ordinary press.
    void HoldReleased();
    // The held tile still holds the same game and can be opened from this page. Only the held
    // tile counts: another player's pointer may have moved the shared focus meanwhile.
    bool HeldTileStill(int tile, const QString& path) const;
    void CancelHold();
    void StartEditing();
    void StopEditing();
    void MoveCarried(int to);
    void SaveOrder();
    // Whether player 1 still holds the button that pressed Enter for the controller navigation
    // (A, or a single Joy-Con's own button for it), on a connected record that owns it.
    bool PadEnterHeld() const;

    // Rare antics on top of the TV effects: the logo falls and comes back, a tile walks off or
    // falls off its hinge. P starts one at will.
    struct Antic {
        enum class Kind { None, LogoFall, Walk, Hinge };
        Kind kind = Kind::None;
        qint64 start = 0;
        QString path; // The tile, for Walk and Hinge.
        int side = 1; // Walks off to / hinges on: -1 left, 1 right.
    };
    void StartAntic(qint64 now, bool at_will);
    void StartTileAntic(Antic::Kind kind, qint64 now);
    // A walking or hanging tile, or one that went away, can't be picked.
    bool IsGone(int index) const;
    // A missing tile comes back once its page has been left.
    void PageChanged();
    // Fills the last page with blank tiles (empty places that can be moved, shaken, walk off
    // and fall off like games) and numbers them.
    void PadBlanks();
    // A click (or a hover) on the logo shakes it; three clicks in a row make it fall.
    void PokeLogo(bool click);
    void AnticTransform(const QRectF& r, qint64 now, QTransform& transform, qreal& legs,
                        qreal& stride) const;
    int PageCount() const;
    // How far a page change still moves the tiles across, in canvas units.
    qreal SlideOffset() const;
    int TileAt(QPoint position) const;
    int BarButtonAt(QPoint position) const;
    void Select(int index);
    void SetZone(Zone zone);
    void PageBy(int delta);
    void Activate();
    void ActivateBar(int button);
    void OpenBanner(int index);
    // Whether a tile is the suspended game's, however either path spells it.
    bool IsSuspendedTile(const Tile& tile) const;
    QString BarLabel(int button) const;
    QColor FocusColor() const;
    bool HasOverlay() const;
    // For a moment after a page closes or the window comes back, presses are ignored, so the
    // press that closed it doesn't also open or start something here.
    void Quiet();
    bool Quieted() const;
    // Player 1 by default: a plugged-in controller no one else uses, else the keyboard. Looked at
    // the first time it can be (shown, no game open, no dialog up) and then whenever a controller
    // is plugged in or removed.
    void CheckPlayerOne();
    void TickEffects();
    void ForwardToDialog(Qt::Key key);
    // Shows the drag strip and window buttons while the window is not full screen.
    void UpdateWindowChrome();
    // A narrow window: the bar drops the clock and shares its width between the buttons.
    bool Compact() const;
    // Starts an effect on the tile (game path) or empty set ("#slotN") with this key.
    void StartEffect(const QString& key, qint64 now);
    // What has the focus, as one number; a change plays the hover sound.
    qint64 FocusKey() const;
    void NoteFocus();
    // Names what has the focus (a tile, an arrow, a button) for screen readers.
    void Announce();

    GameList* games;
    const PlayTime::PlayTimeManager& playtime;
    ControllerNavigation* navigation;
    std::function<bool()> input_allowed;
    PointerHooks pointer_hooks;
    QList<Tile> tiles;
    QTimer rebuild_timer;
    // A tile chosen for a moment plays its game's music (Settings > Game music).
    QTimer music_timer;
    QTimer clock_timer;
    Zone zone = Zone::Grid;
    int selected = 0;        // Tile with the focus while zone is Grid.
    int page = 0;
    int bar_selected = 0;
    int focus_player = -1;   // Pointer that moved the focus last; -1 for keys and controller.
    int mouse_player = 0;    // Whose press made the mouse hold or drag (0: the real mouse).
    QVariantAnimation grow;  // Scale of the focused tile.
    QVariantAnimation slide; // Page change offset.
    int slide_from = 0;
    QString current_path;
    QString suspended_path;
    QString suspended_key; // PathKey() of suspended_path.
    Tile suspended_game;   // Its tile when the library doesn't list it.
    QImage suspended_frame;
    QPointer<Banner> banner;
    QPointer<ControllersPage> controllers;
    QPointer<MultiplayerPanel> multiplayer;
    QPointer<UsersPage> users;
    QPointer<Intro> intro_page;
    bool editing = false;
    bool carrying = false;       // The selected tile moves with the d-pad or the mouse.
    bool mouse_dragging = false; // Carried by the mouse: it follows drag_pos.
    QPointF drag_pos;            // In canvas units.
    QPointF press_pos;
    qint64 drag_page_turn = 0;   // When a tile dragged over an arrow last turned the page.
    QTimer hold_timer;           // A press held this long starts rearranging.
    QTimer hold_poll;            // Watches the controller's Enter button during a hold.
    int hold_tile = -1;
    QString hold_path; // The pressed tile's game: a rebuild may put another in its place.
    HoldSource hold_source = HoldSource::None;
    Antic antic;
    QString missing_path; // The tile that walked or fell off, until its page is left.
    qint64 logo_shake_start = -1000000;
    qint64 last_logo_click = -1000000;
    int logo_clicks = 0;
    bool logo_hovered = false;
    // In the header: 0 the user button, 1 the Discord button.
    int top_selected = 1;
    Core::HID::HIDCore& hid_core;
    InputCommon::InputSubsystem* input_subsystem = nullptr;
    bool controllers_editable = true;
    bool game_in_front = false;

    // TV effects, keyed by game path so a tile keeps its rhythm across pages and reorders.
    QHash<QString, TileEffect> effects;
    QTimer effect_timer;
    QElapsedTimer effect_clock;
    bool was_animating = false;
    bool was_whole = false; // Last frame repainted everything, not just effect tiles.
    QRegion effect_region;  // Where the TV effects drew last frame, in widget pixels.
    qint64 next_effect_at = -1; // When the next random tile acts up.
    QElapsedTimer quiet;
    QElapsedTimer overlay_closed; // Since the Controllers or Multiplayer page last closed.
    QTimer pad_watch;
    std::vector<std::string> pad_keys;
    // Player 1's bindings as Lichii itself last set them: a controller it chose is replaced
    // when unplugged, while nobody changed them.
    std::vector<std::string> auto_bindings;
    // A keyboard player 1's own keys while a pad Lichii gave them stands in for them, to come
    // back when that pad is unplugged.
    std::optional<Settings::PlayerInput> keys_before_pad;
    bool player_one_checked = false;
    qint64 last_focus_key = -1;
    Spotlight::WindowDragBar* drag_bar = nullptr;
    Spotlight::WindowDragBar* controls_bar = nullptr;
    int chrome_width = 0; // Width the window buttons take at the top right.
};

// The page of one game, shown like a channel on a television set: its art on the screen, the
// title below, and Menu / Settings / Start on a shelf.
class Banner final : public QWidget {
    Q_OBJECT

public:
    // from: the tile the banner grows out of, in the parent's coordinates; null for none.
    Banner(const Tile& tile, bool suspended, const QImage& frame, const QString& playtime,
           const QRectF& from, QWidget* parent);

    void RefreshVersion(const Tile& current);
    int ButtonAt(QPoint position) const;

signals:
    void PlayRequested();
    void ResumeRequested();
    void CloseGameRequested();
    void SettingsRequested();
    void BackRequested();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    enum class Button { Play, Close, Settings, Back };
    QList<Button> Buttons() const;
    QString Label(Button button) const;
    QRectF ButtonRect(int index) const;
    QRectF ScreenRect() const;
    void Press(int index);
    // Names the game and the selected button for screen readers.
    void Announce();
    QString GameDetails() const;

    Tile tile;
    bool suspended;
    QImage frame;
    QString playtime_text;
    QRectF from;
    QElapsedTimer age;
    int selected = 0;
    int focus_player = -1;
    QVariantAnimation intro;
    QVariantAnimation drift;
};

// Multiplayer options in a panel in the middle of the Channel home: the same actions as the
// Multiplayer menu (browse rooms, create, join directly, leave, show the room).
class MultiplayerPanel final : public QWidget {
    Q_OBJECT

public:
    MultiplayerPanel(QMenu* menu, QWidget* parent);

signals:
    void Closed();

protected:
    bool event(QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    // Tab is a key like the others here: it never moves the focus to what is behind.
    bool focusNextPrevChild(bool) override {
        return false;
    }
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    QRectF PanelRect() const;
    QRectF RowRect(int index) const;
    int RowAt(QPoint position) const;
    // A row's text as painted: an action's without its mnemonic and trailing dots, or Close.
    QString RowLabel(int index) const;
    // Names the selected row for screen readers.
    void Announce();
    void Trigger(int index);

    QList<QAction*> actions;
    int selected = 0;
    int focus_player = -1;
};

} // namespace Channel
