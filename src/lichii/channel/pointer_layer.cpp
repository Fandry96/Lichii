// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>
#include <utility>
#include <vector>

#include <QApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScopeGuard>

#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/dialog_keys.h"
#include "lichii/channel/own_sticks.h"
#include "lichii/channel/players.h"
#include "lichii/channel/pointer_layer.h"
#include "lichii/util/controller_navigation.h"

namespace Channel {

namespace {

constexpr int PollMs = 8;
constexpr qint64 GyroRestMs = 5000;
// Turning this fast (turns per second) brings the gyro pointer back after the rest.
constexpr float GyroWakeTurns = 0.12f;
constexpr float MenuStick = 0.5f;
constexpr qint64 HideAfterMs = 8000;
constexpr qint64 RecentreHoldMs = 500;
constexpr std::size_t TrailLength = 10;
constexpr std::size_t HandheldIndex = Players::HandheldIndex;

// Bits of Core::HID::NpadButton.
constexpr u64 ButtonA = 1ULL << 0;
constexpr u64 ButtonB = 1ULL << 1;
constexpr u64 StickL = 1ULL << 4;
constexpr u64 ButtonL = 1ULL << 6;
constexpr u64 ButtonR = 1ULL << 7;
constexpr u64 ButtonZL = 1ULL << 8;
constexpr u64 ButtonZR = 1ULL << 9;

constexpr u64 DLeft = 1ULL << 12;
constexpr u64 DUp = 1ULL << 13;
constexpr u64 DRight = 1ULL << 14;
constexpr u64 DDown = 1ULL << 15;

constexpr qint64 NavFirstRepeatMs = 380;
constexpr qint64 NavRepeatMs = 110;
constexpr float NavStick = 0.6f;

constexpr float StickMax = 32767.0f;
// Motion reports rotation in turns per second.
constexpr float TurnsToRadians = 6.2831853f;

} // namespace

PointerLayer::PointerLayer(Core::HID::HIDCore& hid_core_, InputCommon::InputSubsystem* input,
                           QWidget* parent)
    : QWidget(parent), hid_core(hid_core_), pads(std::make_unique<PadReader>(input)) {
    pad_refresh.setInterval(1000);
    connect(&pad_refresh, &QTimer::timeout, this, [this] { pads->Refresh(); });
    setObjectName(QStringLiteral("channelPointerLayer"));
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setFocusPolicy(Qt::NoFocus);
    poll_timer.setInterval(PollMs);
    poll_timer.setTimerType(Qt::PreciseTimer);
    connect(&poll_timer, &QTimer::timeout, this, &PointerLayer::Poll);
    clock.start();
    if (parent) {
        parent->installEventFilter(this);
        setGeometry(parent->rect());
    }
    qApp->installEventFilter(this);
    // Nothing is read under the other home screens: whether the pointers are wanted is checked
    // a few times a second, which reads no input.
    need_timer.setInterval(250);
    connect(&need_timer, &QTimer::timeout, this, &PointerLayer::UpdateRunning);
    need_timer.start();
    hide();
    SetActive(true);
}

PointerLayer::~PointerLayer() {
    qApp->removeEventFilter(this);
}

void PointerLayer::SetEnabledFor(std::function<bool()> enabled) {
    enabled_for = std::move(enabled);
    UpdateRunning();
}

void PointerLayer::SetEmulationState(Pointer::EmulationState new_state) {
    state = new_state;
    SetActive(Pointer::PointersActive(state));
}

void PointerLayer::SetActive(bool new_active) {
    if (active == new_active) {
        return;
    }
    active = new_active;
    UpdateRunning();
    emit ActiveChanged(active);
}

void PointerLayer::UpdateRunning() {
    const bool want = active && enabled_for && enabled_for();
    // As often as the menu frame rate asks, but never slower than 30 times a second. Settings
    // may change it while the layer runs.
    const int interval = std::clamp(Theme::FrameMs(), PollMs, 33);
    if (poll_timer.interval() != interval) {
        poll_timer.setInterval(interval);
    }
    if (running == want) {
        return;
    }
    running = want;
    if (running) {
        // Buttons still held from the game count as held, not as new presses here.
        prime = true;
        last_poll = clock.elapsed();
        pads->Refresh();
        pad_refresh.start();
        own_sticks = OwnSticks::Use(hid_core);
        poll_timer.start();
    } else {
        poll_timer.stop();
        pad_refresh.stop();
        own_sticks.reset();
        // The pads are let go, so their motion sensors go back to how the driver keeps them.
        pads->Clear();
        for (std::size_t i = 0; i < players.size(); ++i) {
            LeaveHover(static_cast<int>(i));
            auto& player = players[i];
            player.visible = false;
            player.trail.clear();
            player.velocity = {};
        }
        hide();
    }
}

QWidget* PointerLayer::TargetAt(QPointF position) const {
    QWidget* host = parentWidget();
    if (!host) {
        return nullptr;
    }
    QWidget* target = host->childAt(position.toPoint());
    return target ? target : host;
}

void PointerLayer::LeaveHover(int index) {
    auto& player = players[static_cast<std::size_t>(index)];
    if (QWidget* last = player.hover_target) {
        player.hover_target = nullptr;
        SendHover(last, {}, index, 1);
    }
}

void PointerLayer::SendHover(const QPointer<QWidget>& target, QPointF position, int index,
                             int kind) {
    if (polling) {
        // After the presses this poll queued before it (see Poll).
        QMetaObject::invokeMethod(
            this,
            [this, target, position, index, kind] {
                // A move the pointer has since left (or the layer stopped) isn't sent.
                const auto& player = players[static_cast<std::size_t>(index)];
                if (kind == 0 && player.hover_target.data() != target.data()) {
                    return;
                }
                const bool was_polling = std::exchange(polling, false);
                SendHover(target, position, index, kind);
                polling = was_polling;
            },
            Qt::QueuedConnection);
        return;
    }
    if (target.isNull()) {
        return;
    }
    sending = true;
    if (kind == 1) {
        QEvent leave(QEvent::Leave);
        QCoreApplication::sendEvent(target, &leave);
    } else {
        target->setProperty("channelPointerPlayer", index);
        const QPointF local = target->mapFrom(parentWidget(), position);
        QMouseEvent move(QEvent::MouseMove, local, mapToGlobal(position), Qt::NoButton,
                         Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(target, &move);
    }
    sending = false;
}

void PointerLayer::Hover(int index) {
    auto& player = players[static_cast<std::size_t>(index)];
    const QPointF pos(player.position.x, player.position.y);
    QWidget* target = TargetAt(pos);
    if (target != player.hover_target) {
        LeaveHover(index);
    }
    if (!target) {
        return;
    }
    player.hover_target = target;
    SendHover(target, pos, index, 0);
}

bool PointerLayer::IsShown(int index) const {
    return index >= 0 && index < MaxPlayers && running &&
           players[static_cast<std::size_t>(index)].visible;
}

std::optional<QPoint> PointerLayer::ShownAt(int index) const {
    if (!IsShown(index)) {
        return std::nullopt;
    }
    const auto& player = players[static_cast<std::size_t>(index)];
    return mapToGlobal(QPointF(player.position.x, player.position.y)).toPoint();
}

void PointerLayer::Click(int index) {
    const auto& player = players[static_cast<std::size_t>(index)];
    const QPointF pos(player.position.x, player.position.y);
    if (QWidget* target = TargetAt(pos)) {
        ClickAt(index, target, pos);
    }
}

void PointerLayer::ClickAt(int index, QWidget* target, QPointF pos) {
    target->setProperty("channelPointerPlayer", index);
    const QPointF local = target->mapFrom(parentWidget(), pos);
    QMouseEvent press(QEvent::MouseButtonPress, local, mapToGlobal(pos), Qt::LeftButton,
                      Qt::LeftButton, Qt::NoModifier);
    QMouseEvent release(QEvent::MouseButtonRelease, local, mapToGlobal(pos), Qt::LeftButton,
                        Qt::NoButton, Qt::NoModifier);
    sending = true;
    QPointer<QWidget> guard(target);
    QCoreApplication::sendEvent(target, &press);
    if (guard) {
        QCoreApplication::sendEvent(target, &release);
    }
    sending = false;
}

QWidget* PointerLayer::KeyTarget(int index) const {
    QWidget* target = QApplication::focusWidget();
    if (target == nullptr || target->window() != window()) {
        const auto& player = players[static_cast<std::size_t>(index)];
        target = TargetAt(QPointF(static_cast<qreal>(player.position.x),
                                  static_cast<qreal>(player.position.y)));
    }
    return target;
}

void PointerLayer::SendKeyTo(int index, QWidget* target, int key) {
    QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
    key_player = index;
    QCoreApplication::sendEvent(target, &press);
    key_player = -1;
}

bool PointerLayer::TakesPresses() const {
    return running && enabled_for && enabled_for();
}

PointerLayer::Press PointerLayer::Aim(int index, int key) const {
    Press press;
    press.player = index;
    press.key = key;
    if (index < 0) {
        press.target = ModalOver(window());
    } else if (key == 0) {
        const auto& player = players[static_cast<std::size_t>(index)];
        press.position = QPointF(static_cast<qreal>(player.position.x),
                                 static_cast<qreal>(player.position.y));
        press.target = TargetAt(press.position);
    } else {
        press.target = KeyTarget(index);
    }
    if (press.target) {
        press.revision = press.target->property(MenuRevisionProperty);
    }
    return press;
}

void PointerLayer::Act(const Press& press) {
    if (!TakesPresses() || press.target.isNull()) {
        return;
    }
    // What it was aimed at changed in place since, by another route (a mapped controller's
    // Enter, a key): its controls there may be others now.
    if (press.target->property(MenuRevisionProperty) != press.revision) {
        return;
    }
    // Every press of a poll is aimed before the first runs. One that reached this widget may have
    // changed what it shows (Close game into its confirmation), and this one was aimed at what it
    // showed before. A press of a later poll is aimed at what it shows then.
    if (press.poll != reached_poll) {
        reached_poll = press.poll;
        reached.clear();
    }
    if (reached.contains(press.target)) {
        return;
    }
    // Noted before it is sent: a press may open a dialog whose event loop runs the next ones.
    if (press.player < 0) {
        if (ModalOver(window()) == press.target) {
            reached.append(press.target);
            SendKeyToDialog(window(), static_cast<Qt::Key>(press.key));
        }
        return;
    }
    // An earlier press opened a dialog, or another program came to the front: this one doesn't
    // reach the page.
    if (ModalOver(window()) != nullptr || !window()->isActiveWindow()) {
        return;
    }
    if (press.key == 0) {
        if (TargetAt(press.position) == press.target) {
            reached.append(press.target);
            ClickAt(press.player, press.target, press.position);
        }
    } else if (KeyTarget(press.player) == press.target) {
        reached.append(press.target);
        SendKeyTo(press.player, press.target, press.key);
    }
}

namespace {

// One player's input for a poll, from their emulated controller or a directly read pad.
struct Input {
    bool connected = false;
    bool direct = false; // A pad read directly, which also navigates the menu.
    u64 buttons = 0;
    bool gyro_seen = false;
    float yaw = 0;   // Turns per second.
    float pitch = 0; // Turns per second.
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0;
    std::string source; // Which controller this is, so a slot changing hands is noticed.
    u64 held = 0;       // What the controller holds, buttons another player owns included.
};

std::string EngineOf(const Settings::PlayerInput& player) {
    return Common::ParamPackage(player.buttons[Settings::NativeButton::A]).Get("engine", "");
}

bool MappedTo(const Settings::PlayerInput& player, const std::string& guid, int port) {
    const Common::ParamPackage param(player.buttons[Settings::NativeButton::A]);
    const std::string engine = param.Get("engine", "");
    return (engine == "sdl" || engine == "joycon") && param.Get("guid", "") == guid &&
           param.Get("port", 0) == port;
}

// Every controller reaches Channel by one route. The first connected record that maps it owns
// it (Players::OwnerOf). The controller navigation reads player 1's and the handheld's records
// while they are connected, the players' controllers are read here for their owners, and a
// controller that no connected record maps is read directly. Records that aren't connected keep
// their mappings but feed nothing. Returns the owning player, or -1.
int OwnerOf(const std::array<Settings::PlayerInput, 10>& players, const std::string& guid,
            int port) {
    return Players::OwnerOf(players, [&](const Settings::PlayerInput& player) {
        return MappedTo(player, guid, port);
    });
}

// The owner of a directly read pad. A record whose A button reads it comes first. Then one that
// reads it through another binding: the other Joy-Con of a pair, or motion from a second
// controller.
int OwnerOf(const std::array<Settings::PlayerInput, 10>& players, const PadReader::Pad& pad) {
    if (const int owner = OwnerOf(players, pad.guid, pad.port); owner >= 0) {
        return owner;
    }
    if (!pad.guid2.empty()) {
        if (const int owner = OwnerOf(players, pad.guid2, pad.port); owner >= 0) {
            return owner;
        }
    }
    const std::string port = std::to_string(pad.port);
    return Players::OwnerOf(players, [&](const Settings::PlayerInput& player) {
        return Players::UsesController(player, pad.guid, pad.guid2, port);
    });
}

// Whether a record's controller acts for `player`: one owned by an earlier player doesn't.
bool OwnsItsController(const std::array<Settings::PlayerInput, 10>& players,
                       const Settings::PlayerInput& record, int player) {
    const Common::ParamPackage param(record.buttons[Settings::NativeButton::A]);
    const std::string engine = param.Get("engine", "");
    if (engine != "sdl" && engine != "joycon") {
        return true;
    }
    return OwnerOf(players, param.Get("guid", ""), param.Get("port", 0)) == player;
}

} // namespace

bool PointerLayer::NavigationKeyOwned(int input, int records) {
    constexpr int buttons = Settings::NativeButton::NumButtons;
    constexpr int sticks = ControllerNavigation::StickInput(Settings::NativeAnalog::NumAnalogs, 0);
    if ((records & 3) == 0 || input < 0 || input >= sticks) {
        return true;
    }
    const auto& players = Settings::values.players.GetValue();
    const auto own = [&](std::size_t record) {
        const auto& player = players[record];
        if (input < buttons) {
            return !Players::ReadsOthersPad(players, 0,
                                            player.buttons[static_cast<std::size_t>(input)],
                                            Settings::NativeButton::A);
        }
        // A stick's key: the direction that sent it (in StickDirection's order).
        const auto stick = static_cast<std::size_t>((input - buttons) / 4);
        const auto direction = static_cast<Players::StickDirection>((input - buttons) % 4);
        return Players::StickKeyActs(players, 0, player.analogs[stick], direction,
                                     Settings::NativeButton::A);
    };
    return ((records & 1) != 0 && own(0)) || ((records & 2) != 0 && own(HandheldIndex));
}

void PointerLayer::Poll() {
    if (!running) {
        return;
    }
    // A press of this poll runs after it returns (see act below), and a hover of a later player
    // in it waits behind that press, so the press acts on what was selected when it was made.
    polling = true;
    const auto done = qScopeGuard([this] { polling = false; });
    OwnSticks::Refresh();
    const qint64 now = clock.elapsed();
    const float dt = std::clamp(static_cast<float>(now - last_poll) / 1000.0f, 0.001f, 0.05f);
    last_poll = now;
    const bool enabled = enabled_for && enabled_for();
    const bool shown = enabled && window()->isActiveWindow();
    // A settings window over the Channel home: directly read pads move through it.
    const bool in_dialog = enabled && !shown && ModalOver(window()) != nullptr;
    const float w = static_cast<float>(width());
    const float h = static_cast<float>(height());
    // On the Controllers page a controller no player uses joins when it presses a button, so its
    // presses don't also move or press anything.
    const QWidget* focus_widget = QApplication::focusWidget();
    const bool joining = focus_widget != nullptr &&
                         focus_widget->property("channelJoining").toBool();
    bool any_visible = false;
    bool repaint = false;
    // Presses run once this poll has returned. One may open a dialog and wait on it, and that
    // dialog's event loop polls again (moving directly read pads through it) only while this poll
    // isn't waiting on the stack: Qt doesn't run a timer inside its own timeout.
    ++polls;
    const auto act = [this](int index, int key) {
        Press press = Aim(index, key);
        press.poll = polls;
        QMetaObject::invokeMethod(this, [this, press] { Act(press); }, Qt::QueuedConnection);
    };

    // Players' emulated controllers first.
    const auto& settings_players = Settings::values.players.GetValue();
    std::array<Input, MaxPlayers> inputs{};
    std::array<bool, MaxPlayers> keyboard_only{};
    for (int i = 0; i < MaxPlayers; ++i) {
        // The settings record of the controller that feeds this player: player 1 plays on the
        // handheld while its own record isn't connected. Connected as the record says, which a
        // suspended game's own disconnect (an unsupported controller type) doesn't change.
        auto feed = static_cast<std::size_t>(i);
        if (i == 0 && !settings_players[0].connected) {
            feed = HandheldIndex;
        }
        const auto& record = settings_players[feed];
        // A record whose A reads a controller an earlier player owns still acts through its
        // other bindings (a key, say), with that controller's inputs left out below.
        if (!record.connected ||
            !(OwnsItsController(settings_players, record, i) ||
              Players::ActsFor(settings_players, i, record, Settings::NativeButton::A))) {
            continue;
        }
        auto* controller = hid_core.GetEmulatedControllerByIndex(feed);
        if (!controller) {
            continue;
        }
        Input& in = inputs[static_cast<std::size_t>(i)];
        in.connected = true;
        // With what feeds it: buttons held on a controller just given to this player aren't
        // new presses.
        in.source = "player:" + std::to_string(feed) + ':' +
                    settings_players[feed].buttons[Settings::NativeButton::A];
        // A binding that reads a controller another player owns is that player's
        // (Players::PadOwner): it acts for this one on no route, here or through the controller
        // navigation. Only what is pressed or moved is looked at, as this runs every poll.
        const auto others = [&](const std::string& binding) {
            return Players::ReadsOthersPad(settings_players, i, binding, Settings::NativeButton::A);
        };
        u64 buttons = static_cast<u64>(controller->GetNpadButtons().raw);
        in.held = buttons;
        // The native buttons A to DDown are the npad bits of the same number.
        for (std::size_t b = 0; b <= Settings::NativeButton::DDown; ++b) {
            if (((buttons >> b) & 1) != 0 && others(record.buttons[b])) {
                buttons &= ~(1ULL << b);
            }
        }
        in.buttons = buttons;
        const auto motions = controller->GetMotions();
        const auto gyro_of = [&](std::size_t motion) {
            const auto gyro = motions[motion].gyro;
            return gyro.Length() == 0.0f || others(record.motions[motion]) ? decltype(gyro){}
                                                                           : gyro;
        };
        auto gyro = gyro_of(0);
        if (gyro.Length() == 0.0f) {
            gyro = gyro_of(1);
        }
        in.gyro_seen = gyro.Length() > 1e-5f;
        in.yaw = gyro.elems[2];
        in.pitch = gyro.elems[0];
        // A stick moves as far as this player's own bindings move it (OwnSticks): one on
        // another player's controller doesn't, and of a stick made from buttons, a direction or
        // modifier there neither cancels nor shortens the rest.
        const auto sticks = controller->GetSticks();
        const auto own_stick = [&](const auto& stick, std::size_t analog) {
            if (const auto own = OwnSticks::Read(feed, analog)) {
                return std::pair{own->x, own->y};
            }
            return std::pair{static_cast<float>(stick.x) / StickMax,
                             static_cast<float>(stick.y) / StickMax};
        };
        std::tie(in.left_x, in.left_y) = own_stick(sticks.left, Settings::NativeAnalog::LStick);
        std::tie(in.right_x, in.right_y) = own_stick(sticks.right, Settings::NativeAnalog::RStick);
        // A free pad may join a player on the keyboard alone: not one whose sticks, buttons or
        // motion read a controller too.
        const std::string engine = EngineOf(settings_players[feed]);
        keyboard_only[static_cast<std::size_t>(i)] =
            (engine.empty() || engine == "keyboard") &&
            !Players::ReadsController(settings_players[feed]);
    }

    // Then every game controller read directly. One a connected record maps (see OwnerOf) lends
    // its owner its gyro when the mapping has none (motion on keys, say); any other takes the
    // first free player. Owned pads go first, so a free pad never takes the player of an owner
    // that reads a pad of its own (below).
    std::array<bool, MaxPlayers> taken{};
    const auto snapshot = pads->Snapshot();
    const auto read_pad = [&](const PadReader::Pad& pad, int slot) {
        const bool owner_reads = slot >= 0 && inputs[static_cast<std::size_t>(slot)].connected;
        // A Joy-Con pair read directly (free, or its owner's record gave no input) is read once,
        // as the pair: not again Joy-Con by Joy-Con.
        if (const auto* pair = PadReader::PairOf(pad, snapshot);
            !owner_reads && pair != nullptr && OwnerOf(settings_players, *pair) == slot) {
            return;
        }
        // An owner reads one controller directly at most.
        if (slot >= 0 && !owner_reads && taken[static_cast<std::size_t>(slot)]) {
            return;
        }
        if (owner_reads) {
            Input& in = inputs[static_cast<std::size_t>(slot)];
            if (!in.gyro_seen && pad.has_gyro) {
                in.gyro_seen = true;
                in.yaw = pad.yaw;
                in.pitch = pad.pitch;
            }
            return;
        }
        // An owner whose record gave no input (it acts through a controller an earlier player
        // owns) reads this pad of its own directly.
        for (int i = 0; slot < 0 && i < MaxPlayers; ++i) {
            const auto s = static_cast<std::size_t>(i);
            if (!taken[s] && (!inputs[s].connected || keyboard_only[s])) {
                slot = i;
            }
        }
        if (slot < 0) {
            return;
        }
        const auto s = static_cast<std::size_t>(slot);
        taken[s] = true;
        // A player after the first on the keyboard alone keeps their keys beside the pad that
        // joins them: both press, and each stick goes as far as the further of the two moves it.
        // Player 1's keys reach the menu through the controller navigation already.
        const Input keys = slot != 0 && inputs[s].connected ? inputs[s] : Input{};
        inputs[s] = Input{true,       true,        pad.buttons,  pad.has_gyro, pad.yaw,
                          pad.pitch,  pad.left_x,  pad.left_y,   pad.right_x,  pad.right_y};
        inputs[s].source = "pad:" + pad.guid + ":" + pad.guid2 + ":" + std::to_string(pad.port);
        inputs[s].held = pad.buttons;
        if (keys.connected) {
            Input& in = inputs[s];
            in.buttons |= keys.buttons;
            in.held |= keys.held;
            in.source += '|' + keys.source;
            const auto further = [](float& x, float& y, float key_x, float key_y) {
                if (key_x * key_x + key_y * key_y > x * x + y * y) {
                    x = key_x;
                    y = key_y;
                }
            };
            further(in.left_x, in.left_y, keys.left_x, keys.left_y);
            further(in.right_x, in.right_y, keys.right_x, keys.right_y);
        }
    };
    std::vector<int> owners;
    owners.reserve(snapshot.size());
    for (const auto& pad : snapshot) {
        owners.push_back(OwnerOf(settings_players, pad));
    }
    for (const bool owned : {true, false}) {
        for (std::size_t p = 0; p < snapshot.size(); ++p) {
            if ((owners[p] >= 0) == owned) {
                read_pad(snapshot[p], owners[p]);
            }
        }
    }

    for (int i = 0; i < MaxPlayers; ++i) {
        auto& player = players[static_cast<std::size_t>(i)];
        const Input& in = inputs[static_cast<std::size_t>(i)];
        if (!in.connected) {
            if (player.connected || player.visible) {
                LeaveHover(i);
                player = Player{};
                repaint = true;
            }
            continue;
        }
        if (!player.connected) {
            player.connected = true;
            player.position = Pointer::StartPosition(i, w, h);
        }

        const u64 buttons = in.buttons;
        // Another controller took this slot: what it holds now isn't a new press.
        const bool fresh = prime || player.source != in.source;
        player.source = in.source;
        // Nor is a button that was held while another player owned it (left out of `buttons`)
        // and became this player's: it presses once it is let go and pressed again.
        u64 pressed = fresh ? 0 : (buttons & ~player.held);
        player.buttons = buttons;
        player.held = in.held;
        if (joining && in.direct) {
            player.nav_key = 0;
            continue;
        }

        // A directly read pad moves the menu focus with the d-pad and left stick, as player 1's
        // mapped controller does through the controller navigation.
        int nav = 0;
        if (in.direct) {
            if ((buttons & DUp) || in.left_y > NavStick) {
                nav = Qt::Key_Up;
            } else if ((buttons & DDown) || in.left_y < -NavStick) {
                nav = Qt::Key_Down;
            } else if ((buttons & DLeft) || in.left_x < -NavStick) {
                nav = Qt::Key_Left;
            } else if ((buttons & DRight) || in.left_x > NavStick) {
                nav = Qt::Key_Right;
            }
        }
        const auto navigate = [&] {
            if (fresh || nav == 0) {
                // A direction held when the pad took this slot waits to be let go: it doesn't
                // repeat, and a new press moves at once.
                player.nav_key = nav;
                player.nav_next = std::numeric_limits<qint64>::max();
                return;
            }
            if (nav != player.nav_key) {
                player.nav_key = nav;
                player.nav_next = now + NavFirstRepeatMs;
            } else if (now >= player.nav_next) {
                player.nav_next = now + NavRepeatMs;
            } else {
                return;
            }
            // The focus moved by keys: the pointer steps aside so A acts on the focus.
            LeaveHover(i);
            player.visible = false;
            player.trail.clear();
            repaint = true;
            // To the page, or to the dialog over the window.
            act(window()->isActiveWindow() ? i : -1, nav);
        };

        if (in_dialog && in.direct) {
            navigate();
            if (pressed & ButtonA) {
                act(-1, Qt::Key_Return);
            }
            if (pressed & ButtonB) {
                act(-1, Qt::Key_Escape);
            }
            continue;
        }
        if (!shown) {
            continue;
        }
        navigate();

        // Moving the menu with the d-pad or the stick turns the gyro pointer off; it comes back
        // when neither has been touched for 5 seconds and the controller is turned.
        const bool dpad_used = (buttons & (DUp | DDown | DLeft | DRight)) != 0;
        const bool stick_used = (i == 0 || in.direct) &&
                                (std::abs(in.left_x) > MenuStick || std::abs(in.left_y) > MenuStick);
        const bool nav_input = dpad_used || stick_used;
        if (nav_input) {
            player.last_nav_input = now;
            player.gyro_off = true;
            // What the pointer still glides by doesn't bring it back while the focus moves.
            player.velocity = {};
            if (player.visible) {
                LeaveHover(i);
                player.visible = false;
                player.trail.clear();
                repaint = true;
            }
        }
        float yaw = in.yaw;
        float pitch = in.pitch;
        if (player.gyro_off) {
            const bool turning = std::abs(in.yaw) + std::abs(in.pitch) > GyroWakeTurns;
            if (now - player.last_nav_input >= GyroRestMs && turning) {
                player.gyro_off = false;
            } else {
                yaw = 0;
                pitch = 0;
            }
        }

        // Gyro: yaw turns the pointer left and right, pitch moves it up and down.
        if (in.gyro_seen) {
            player.seen_gyro = true;
        }
        float stick_x = in.right_x;
        float stick_y = in.right_y;
        if (i != 0 && !in.direct && std::abs(stick_x) + std::abs(stick_y) < 0.2f) {
            // Other mapped players may point with the left stick too; player 1's and directly
            // read pads' move the focus.
            stick_x = in.left_x;
            stick_y = in.left_y;
        }
        const auto step = Pointer::Advance(player.position, player.velocity, player.seen_gyro,
                                           yaw * TurnsToRadians, pitch * TurnsToRadians,
                                           stick_x, stick_y, dt, w, h);
        const float moved = std::abs(step.position.x - player.position.x) +
                            std::abs(step.position.y - player.position.y);
        player.position = step.position;
        player.velocity = step.velocity;

        // Hold the left stick in to bring the pointer back to the middle: from a press of this
        // player's, not from one held when the stick became theirs.
        if ((buttons & StickL) == 0) {
            player.recentre_since = -1;
        } else if ((pressed & StickL) != 0) {
            player.recentre_since = now;
        } else if (player.recentre_since >= 0 && now - player.recentre_since >= RecentreHoldMs) {
            player.position = Pointer::Centre(w, h);
            player.velocity = {};
            player.recentre_since = now + 1000000; // Once per hold.
            player.last_motion = now;
            player.visible = true;
            Hover(i);
        }

        if (moved > 0.4f && !nav_input) {
            player.visible = true;
            player.last_motion = now;
            Hover(i);
        }
        if (player.visible && now - player.last_motion > HideAfterMs) {
            LeaveHover(i);
            player.visible = false;
            player.trail.clear();
            repaint = true;
        }
        if (player.visible) {
            player.trail.push_front(QPointF(player.position.x, player.position.y));
            while (player.trail.size() > TrailLength) {
                player.trail.pop_back();
            }
            repaint = true;
            any_visible = true;
        }

        if (pressed != 0) {
            if (in.direct) {
                // A clicks under the pointer while it shows, otherwise presses the focus.
                if (pressed & ButtonA) {
                    act(i, player.visible ? 0 : Qt::Key_Return);
                }
                if (pressed & ButtonB) {
                    act(i, Qt::Key_Escape);
                }
            } else {
                // Player 1's A and B already reach the page as Enter and Escape through the
                // controller navigation, which acts on what the pointer hovers.
                if ((pressed & ButtonA) && i != 0) {
                    // Under the pointer only while it shows; a hidden one presses the focus.
                    act(i, player.visible ? 0 : Qt::Key_Return);
                }
                if ((pressed & ButtonB) && i != 0) {
                    act(i, Qt::Key_Escape);
                }
            }
            if (pressed & (ButtonL | ButtonZL)) {
                act(i, Qt::Key_PageUp);
            }
            if (pressed & (ButtonR | ButtonZR)) {
                act(i, Qt::Key_PageDown);
            }
        }
    }
    prime = false;

    const bool want_visible = shown && any_visible;
    if (want_visible != isVisible()) {
        setVisible(want_visible);
    }
    if (want_visible) {
        raise();
    }
    if (repaint && isVisible()) {
        update();
    }
}

bool PointerLayer::eventFilter(QObject* watched, QEvent* event) {
    if (watched == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(parentWidget()->rect());
        for (auto& player : players) {
            player.position =
                Pointer::Clamp(player.position, static_cast<float>(width()),
                               static_cast<float>(height()));
        }
    } else if (running && !sending && event->type() == QEvent::MouseMove) {
        // The mouse moves player 1's pointer while it is over the window: the page itself (the
        // pause menu paints its tiles on it) or anything on it. Nothing is done under the other
        // home screens, where the pointers aren't read.
        auto* widget = qobject_cast<QWidget*>(watched);
        if (widget && widget->window() == window() && parentWidget() &&
            (widget == parentWidget() || parentWidget()->isAncestorOf(widget))) {
            const auto* mouse = static_cast<QMouseEvent*>(event);
            const QPointF pos = parentWidget()->mapFromGlobal(mouse->globalPosition());
            auto& player = players[0];
            player.position = Pointer::Clamp({static_cast<float>(pos.x()),
                                              static_cast<float>(pos.y())},
                                             static_cast<float>(width()),
                                             static_cast<float>(height()));
            player.velocity = {};
            player.trail.clear();
        }
    }
    return QWidget::eventFilter(watched, event);
}

void PointerLayer::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const qreal scale = std::max(1.0, std::min(width(), height()) / 560.0);
    // A mouse-style arrow, tip at the origin, in units of the classic 12 x 19 cursor.
    QPainterPath arrow;
    arrow.moveTo(0, 0);
    arrow.lineTo(0, 17);
    arrow.lineTo(4.2, 13.2);
    arrow.lineTo(7.2, 19.6);
    arrow.lineTo(10.0, 18.4);
    arrow.lineTo(7.0, 12.2);
    arrow.lineTo(12.4, 12.2);
    arrow.closeSubpath();
    // Draw player 1 last so it sits on top.
    for (int i = MaxPlayers - 1; i >= 0; --i) {
        const auto& player = players[static_cast<std::size_t>(i)];
        if (!player.visible || player.trail.empty()) {
            continue;
        }
        const QColor color = Theme::PlayerColor(i);
        const QPointF tip = player.trail.front();
        p.save();
        p.translate(tip);
        p.scale(scale * 1.35, scale * 1.35);
        // Soft shadow, then the coloured arrow with a white edge so it reads on any art.
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(0, 0, 0, 70));
        p.drawPath(arrow.translated(1.2, 1.6));
        p.setBrush(color);
        p.setPen(QPen(Qt::white, 1.3, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.drawPath(arrow);
        p.restore();

        // The player number on a small tag beside the arrow.
        p.setFont(Theme::Font(static_cast<int>(11 * scale), 800));
        const QString label = QStringLiteral("P%1").arg(i + 1);
        const qreal tw = p.fontMetrics().horizontalAdvance(label) + 10 * scale;
        const QRectF tag(tip.x() + 15 * scale, tip.y() + 19 * scale, tw, 17 * scale);
        p.setPen(QPen(Qt::white, 1.2));
        p.setBrush(color);
        p.drawRoundedRect(tag, tag.height() / 2, tag.height() / 2);
        p.setPen(Qt::white);
        p.drawText(tag, Qt::AlignCenter, label);
    }
}

} // namespace Channel
