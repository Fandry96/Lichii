// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <vector>

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

#include "common/input.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/main.h"
#include "lichii/channel/canvas.h"
#include "lichii/channel/pad_reader.h"
#include "qt_common/config/qt_config.h"
#include "lichii/channel/channel_art.h"
#include "lichii/channel/channel_theme.h"
#include "lichii/channel/controllers_page.h"
#include "lichii/channel/players.h"
#include "lichii/channel/sounds.h"
#include "lichii/spotlight/theme.h"

namespace Channel {

namespace {

constexpr int Columns = 4;
constexpr qint64 JoinRumbleMs = 450;
constexpr qint64 ResendMs = 400;

constexpr Common::Input::VibrationStatus StrongVibration{
    .low_amplitude = 0.9f,
    .low_frequency = 160.0f,
    .high_amplitude = 0.9f,
    .high_frequency = 320.0f,
    .type = Common::Input::VibrationAmplificationType::Linear,
};
constexpr Common::Input::VibrationStatus StopVibration{
    .low_amplitude = 0.0f,
    .low_frequency = 160.0f,
    .high_amplitude = 0.0f,
    .high_frequency = 320.0f,
    .type = Common::Input::VibrationAmplificationType::Linear,
};

QString TypeName(Settings::ControllerType type) {
    switch (type) {
    case Settings::ControllerType::ProController:
        return ControllersPage::tr("Pro Controller");
    case Settings::ControllerType::DualJoyconDetached:
        return ControllersPage::tr("Dual Joycons");
    case Settings::ControllerType::LeftJoycon:
        return ControllersPage::tr("Left Joycon");
    case Settings::ControllerType::RightJoycon:
        return ControllersPage::tr("Right Joycon");
    case Settings::ControllerType::Handheld:
        return ControllersPage::tr("Handheld");
    case Settings::ControllerType::GameCube:
        return ControllersPage::tr("GameCube Controller");
    default:
        return ControllersPage::tr("Controller");
    }
}

QString DeviceName(const Settings::PlayerInput& player) {
    const Common::ParamPackage param(player.buttons[Settings::NativeButton::A]);
    const std::string engine = param.Get("engine", "");
    if (engine.empty()) {
        // Nothing on A, but other buttons or the sticks may be on keys or a controller.
        if (Players::OnKeyboard(player, Settings::NativeButton::A)) {
            return ControllersPage::tr("Keyboard");
        }
        return Players::ReadsController(player) ? ControllersPage::tr("Gamepad")
                                                : ControllersPage::tr("No device");
    }
    if (engine == "any") {
        return ControllersPage::tr("Any");
    }
    if (engine == "keyboard") {
        return ControllersPage::tr("Keyboard");
    }
    if (engine == "sdl") {
        return ControllersPage::tr("Gamepad");
    }
    if (engine == "cemuhookudp") {
        return ControllersPage::tr("Motion server");
    }
    return QString::fromStdString(engine);
}

bool HasMotion(const Settings::PlayerInput& player) {
    return !player.motions[Settings::NativeMotion::MotionLeft].empty() ||
           !player.motions[Settings::NativeMotion::MotionRight].empty();
}

// A on a key, or A unbound with keys set for other buttons.
bool IsKeyboard(const Settings::PlayerInput& player) {
    return Players::OnKeyboard(player, Settings::NativeButton::A);
}

// The keyboard's key for a binding as Settings > Controls first sets it.
std::string DefaultKey(Players::BindingKind kind, std::size_t index) {
    if (kind == Players::BindingKind::Button) {
        return InputCommon::GenerateKeyboardParam(QtConfig::default_buttons[index]);
    }
    if (kind == Players::BindingKind::Analog) {
        const auto& keys = QtConfig::default_analogs[index];
        return InputCommon::GenerateAnalogParamFromKeys(keys[0], keys[1], keys[2], keys[3],
                                                        QtConfig::default_stick_mod[index], 0.5f);
    }
    return InputCommon::GenerateKeyboardParam(QtConfig::default_motions[index]);
}

// Outline drawings of each kind of controller, and of a keyboard: strokes only, no fill. Each
// body is one outline (its parts joined into a single shape), and every button sits clear of
// the outline and of the other buttons, so no two shapes cross.
void PaintDevice(QPainter& p, const QRectF& area, Settings::ControllerType type, bool keyboard,
                 const QColor& ink) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    // Drawn on a 100 x 64 grid centred in the area.
    const qreal unit = std::min(area.width() / 100.0, area.height() / 64.0);
    if (unit <= 0) {
        p.restore();
        return;
    }
    const qreal stroke = std::max(2.0, area.width() / 70);
    p.translate(area.center());
    p.scale(unit, unit);
    p.translate(-50, -32);
    p.setPen(QPen(ink, stroke / unit, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);

    const auto stick = [&](QPointF at, qreal r) {
        p.drawEllipse(at, r, r);
        p.drawEllipse(at, r * 0.5, r * 0.5);
    };
    // Four round buttons in a diamond; s sets the spread.
    const auto face = [&](QPointF at, qreal s) {
        for (const QPointF d : {QPointF(0, -1), QPointF(1, 0), QPointF(0, 1), QPointF(-1, 0)}) {
            p.drawEllipse(at + d * s * 1.5, s * 0.62, s * 0.62);
        }
    };
    // A cross pad as one outline.
    const auto dpad = [&](QPointF at, qreal s) {
        QPainterPath upright;
        upright.addRoundedRect(QRectF(at.x() - s * 0.5, at.y() - s * 1.5, s, s * 3), s * 0.2,
                               s * 0.2);
        QPainterPath across;
        across.addRoundedRect(QRectF(at.x() - s * 1.5, at.y() - s * 0.5, s * 3, s), s * 0.2,
                              s * 0.2);
        p.drawPath(upright.united(across));
    };
    const auto dot = [&](QPointF at, qreal r) { p.drawEllipse(at, r, r); };
    const auto rotated_ellipse = [](QPointF centre, qreal rx, qreal ry, qreal degrees) {
        QPainterPath ellipse;
        ellipse.addEllipse(QPointF(0, 0), rx, ry);
        QTransform t;
        t.translate(centre.x(), centre.y());
        t.rotate(degrees);
        return t.map(ellipse);
    };
    // One half of a split pair, 16 x 44 at `origin`: round on its outer side, nearly square on
    // the inner one. Left halves carry the stick on top, right halves the buttons.
    const auto half_outline = [](QPointF origin, bool left_half) {
        QPainterPath path;
        const QRectF r(origin, QSizeF(16, 44));
        constexpr qreal outer = 8;
        constexpr qreal inner = 2;
        if (left_half) {
            path.moveTo(r.right() - inner, r.top());
            path.lineTo(r.left() + outer, r.top());
            path.arcTo(QRectF(r.left(), r.top(), outer * 2, outer * 2), 90, 90);
            path.lineTo(r.left(), r.bottom() - outer);
            path.arcTo(QRectF(r.left(), r.bottom() - outer * 2, outer * 2, outer * 2), 180, 90);
            path.lineTo(r.right() - inner, r.bottom());
            path.arcTo(QRectF(r.right() - inner * 2, r.bottom() - inner * 2, inner * 2, inner * 2),
                       270, 90);
            path.lineTo(r.right(), r.top() + inner);
            path.arcTo(QRectF(r.right() - inner * 2, r.top(), inner * 2, inner * 2), 0, 90);
        } else {
            path.moveTo(r.left() + inner, r.top());
            path.lineTo(r.right() - outer, r.top());
            path.arcTo(QRectF(r.right() - outer * 2, r.top(), outer * 2, outer * 2), 90, -90);
            path.lineTo(r.right(), r.bottom() - outer);
            path.arcTo(QRectF(r.right() - outer * 2, r.bottom() - outer * 2, outer * 2, outer * 2),
                       0, -90);
            path.lineTo(r.left() + inner, r.bottom());
            path.arcTo(QRectF(r.left(), r.bottom() - inner * 2, inner * 2, inner * 2), 270, -90);
            path.lineTo(r.left(), r.top() + inner);
            path.arcTo(QRectF(r.left(), r.top(), inner * 2, inner * 2), 180, -90);
        }
        path.closeSubpath();
        return path;
    };
    const auto half_parts = [&](QPointF origin, bool left_half) {
        const qreal x = origin.x() + 8;
        if (left_half) {
            stick(QPointF(x, origin.y() + 13), 4.2);
            face(QPointF(x, origin.y() + 27), 2.6);
            dot(QPointF(origin.x() + 12, origin.y() + 4.5), 1.1);
        } else {
            face(QPointF(x, origin.y() + 13), 2.6);
            stick(QPointF(x, origin.y() + 27), 4.2);
            dot(QPointF(origin.x() + 4, origin.y() + 4.5), 1.1);
        }
    };

    if (keyboard) {
        // A keyboard: a frame with three rows of keys and a space bar, all apart.
        p.drawRoundedRect(QRectF(10, 17, 80, 31), 3, 3);
        constexpr qreal key = 5;
        constexpr qreal step = 6.2;
        for (int row = 0; row < 3; ++row) {
            const qreal x0 = 13.4 + row * 1.8;
            const qreal y = 20.5 + row * step;
            for (int k = 0; k < 12 - row; ++k) {
                p.drawRoundedRect(QRectF(x0 + k * step, y, key, key), 1, 1);
            }
        }
        p.drawRoundedRect(QRectF(30, 20.5 + 3 * step, 40, key), 1, 1);
        p.restore();
        return;
    }

    switch (type) {
    case Settings::ControllerType::DualJoyconDetached: {
        // Two halves standing apart.
        const QPointF left(31, 10);
        const QPointF right(53, 10);
        p.drawPath(half_outline(left, true));
        p.drawPath(half_outline(right, false));
        half_parts(left, true);
        half_parts(right, false);
        break;
    }
    case Settings::ControllerType::LeftJoycon:
    case Settings::ControllerType::RightJoycon: {
        // A single half held sideways.
        const bool left = type == Settings::ControllerType::LeftJoycon;
        p.translate(50, 32);
        p.rotate(left ? -90 : 90);
        p.scale(1.15, 1.15);
        const QPointF origin(-8, -22);
        p.drawPath(half_outline(origin, left));
        half_parts(origin, left);
        break;
    }
    case Settings::ControllerType::Handheld: {
        // Both halves joined to a screen as one body, with the screen inset.
        const QPointF left(12, 10);
        const QPointF right(72, 10);
        QPainterPath body = half_outline(left, true);
        body = body.united(half_outline(right, false));
        body.addRect(QRectF(27.9, 10, 44.2, 44));
        p.drawPath(body.simplified());
        p.drawRoundedRect(QRectF(32, 14, 36, 36), 2, 2);
        half_parts(left, true);
        half_parts(right, false);
        break;
    }
    case Settings::ControllerType::GameCube: {
        // A round body with two round grips; a big main button with three small ones around
        // it, a small second stick.
        QPainterPath body;
        body.addRoundedRect(QRectF(22, 14, 56, 26), 13, 13);
        body = body.united(rotated_ellipse(QPointF(28, 42), 9, 12, 15));
        body = body.united(rotated_ellipse(QPointF(72, 42), 9, 12, -15));
        p.drawPath(body.simplified());
        stick(QPointF(34, 24), 6);
        dot(QPointF(66, 25), 4.5);
        dot(QPointF(59.5, 29.5), 2);
        dot(QPointF(72.5, 20.5), 2);
        dot(QPointF(62, 18.5), 2);
        stick(QPointF(55, 33.5), 3.2);
        dpad(QPointF(42, 34), 2.4);
        dot(QPointF(50, 24), 1.5);
        break;
    }
    case Settings::ControllerType::ProController: {
        // A wide body flowing into two grips; sticks offset, a cross pad and four buttons.
        QPainterPath body;
        body.addRoundedRect(QRectF(20, 10, 60, 30), 13, 13);
        body = body.united(rotated_ellipse(QPointF(28, 40), 9, 13, 20));
        body = body.united(rotated_ellipse(QPointF(72, 40), 9, 13, -20));
        p.drawPath(body.simplified());
        stick(QPointF(33, 21), 6);
        face(QPointF(67, 22), 3.6);
        dpad(QPointF(42, 32), 2.8);
        stick(QPointF(58, 32), 5);
        dot(QPointF(44, 16.5), 1.5);
        dot(QPointF(56, 16.5), 1.5);
        break;
    }
    default: {
        // Any other pad: a rounded bar with round ends, a cross pad, four buttons and two small
        // keys in the middle.
        QPainterPath body;
        body.addEllipse(QPointF(30, 32), 16, 16);
        body.addEllipse(QPointF(70, 32), 16, 16);
        body.addRect(QRectF(30, 18, 40, 28));
        p.drawPath(body.simplified());
        dpad(QPointF(30, 32), 3.2);
        face(QPointF(70, 32), 3.6);
        p.drawRoundedRect(QRectF(42, 34.8, 6, 2.4), 1.2, 1.2);
        p.drawRoundedRect(QRectF(52, 34.8, 6, 2.4), 1.2, 1.2);
        break;
    }
    }
    p.restore();
}

} // namespace

ControllersPage::ControllersPage(Core::HID::HIDCore& hid_core_, InputCommon::InputSubsystem* input_,
                                 QWidget* parent)
    : QWidget(parent), hid_core(hid_core_), input(input_),
      pads(std::make_unique<PadReader>(input_)) {
    setObjectName(QStringLiteral("channelControllers"));
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    // Tells the pointer layer that controllers pressing a button here join rather than click.
    setProperty("channelJoining", true);
    clock.start();
    // The press that opened this page doesn't also act on it.
    quiet_until = 400;
    pads->Refresh();
    pad_timer.setInterval(16);
    connect(&pad_timer, &QTimer::timeout, this, &ControllersPage::PollPads);
    pad_timer.start();
    connect(&Art::Player::Instance(), &Art::Player::FrameChanged, this,
            qOverload<>(&QWidget::update));
}

ControllersPage::~ControllersPage() {
    for (auto& [device, rumble] : rumbles) {
        if (rumble.device) {
            rumble.device->SetVibration(StopVibration);
        }
    }
}

void ControllersPage::SetEditable(bool editable_) {
    editable = editable_;
    setProperty("channelJoining", editable);
    if (!editable) {
        picked = -1;
    }
    update();
}

QRectF ControllersPage::CardRect(int player) const {
    const qreal margin = std::max(32.0, Canvas::Width(this) * 0.05);
    const qreal gap = std::max(14.0, Canvas::Width(this) * 0.015);
    const qreal top = 110;
    const qreal bottom = Canvas::Height(this) - 150;
    const qreal card_w = (Canvas::Width(this) - 2 * margin - gap * (Columns - 1)) / Columns;
    const qreal card_h = std::min(card_w * 1.05, (bottom - top - gap) / 2);
    const qreal used = card_h * 2 + gap;
    const qreal y0 = top + (bottom - top - used) / 2;
    const int col = player % Columns;
    const int row = player / Columns;
    return QRectF(margin + col * (card_w + gap), y0 + row * (card_h + gap), card_w, card_h);
}

QRectF ControllersPage::ActionRect(int index) const {
    const int count = static_cast<int>(Action::Count);
    const qreal gap = 16;
    const qreal w = std::clamp((Canvas::Width(this) - 64.0 - gap * (count - 1)) / count, 120.0, 250.0);
    const qreal h = 60;
    const qreal total = w * count + gap * (count - 1);
    return QRectF((Canvas::Width(this) - total) / 2 + index * (w + gap), Canvas::Height(this) - h - 48, w, h);
}

int ControllersPage::CardAt(QPoint position) const {
    for (int i = 0; i < Players::MaxPlayers; ++i) {
        if (CardRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

int ControllersPage::ActionAt(QPoint position) const {
    for (int i = 0; i < static_cast<int>(Action::Count); ++i) {
        if (ActionRect(i).contains(position)) {
            return i;
        }
    }
    return -1;
}

void ControllersPage::Apply(std::initializer_list<int> players) {
    ReleaseHandheld(hid_core);
    for (const int index : players) {
        if (auto* controller = hid_core.GetEmulatedControllerByIndex(static_cast<std::size_t>(index))) {
            controller->ReloadFromSettings();
        }
    }
    emit Changed();
    update();
}

void ControllersPage::Pick(int player) {
    if (!editable || player < 0) {
        return;
    }
    Sounds::Click();
    if (picked < 0) {
        picked = player;
    } else if (picked == player) {
        picked = -1;
    } else {
        auto& players = Settings::values.players.GetValue();
        const int from = picked;
        picked = -1;
        if (Players::Swap(players, from, player)) {
            if (finding_player == from || finding_player == player) {
                finding_player = finding_player == from ? player : from;
            }
            Apply({from, player});
        }
    }
    update();
}

void ControllersPage::Shift(int direction) {
    if (!editable) {
        return;
    }
    auto& players = Settings::values.players.GetValue();
    const int from = selected;
    const int to = Players::Shift(players, from, direction);
    if (to != from) {
        selected = to;
        if (picked == from || picked == to) {
            picked = picked == from ? to : from;
        }
        if (finding_player == from || finding_player == to) {
            finding_player = finding_player == from ? to : from;
        }
        Apply({from, to});
    }
}

void ControllersPage::ToggleConnection(int player) {
    if (!editable || player < 0) {
        return;
    }
    auto& players = Settings::values.players.GetValue();
    if (Players::Disconnect(players, player)) {
        if (finding_player == player) {
            StopFind();
        }
    } else {
        // Connect brings back the player's own controller, with its bindings, also while it is
        // unplugged (it works again when plugged back in). Every binding counts, not only A's.
        // A player without one becomes the keyboard. One whose controller another connected
        // player reads now plays on the keyboard where it read that controller, which stays
        // theirs. Player 1 takes its controller back from the handheld, which Apply() releases.
        auto& record = players[static_cast<std::size_t>(player)];
        std::vector<std::size_t> holders;
        for (std::size_t other = 0; other <= Players::HandheldIndex; ++other) {
            if (other != static_cast<std::size_t>(player) && players[other].connected &&
                !(player == 0 && other == Players::HandheldIndex) &&
                Players::SharesController(record, players[other])) {
                holders.push_back(other);
            }
        }
        if (holders.empty() && Players::ReadsController(record) && !IsKeyboard(record)) {
            record.connected = true;
            if (const std::string device = DeviceOf(player); !device.empty()) {
                const Common::ParamPackage wanted(device);
                const auto snapshot = pads->Snapshot();
                if (std::any_of(snapshot.begin(), snapshot.end(), [&](const auto& pad) {
                        return pad.guid == wanted.Get("guid", "") &&
                               pad.port == wanted.Get("port", 0);
                    })) {
                    StartRumble(device, JoinRumbleMs);
                }
            }
        } else if (holders.empty()) {
            // Keys set in Settings > Controls stay.
            MapKeyboard(player);
        } else {
            // Each binding on another player's controller takes its default key. The rest stays:
            // keys set in Settings > Controls, and a controller no one else reads.
            for (const std::size_t other : holders) {
                Players::ReplaceShared(record, players[other], DefaultKey);
            }
            if (IsKeyboard(record) &&
                record.controller_type == Settings::ControllerType::GameCube) {
                record.controller_type = Settings::ControllerType::ProController;
            }
            // Only the handheld record is a handheld.
            if (record.controller_type == Settings::ControllerType::Handheld) {
                record.controller_type = Settings::ControllerType::ProController;
            }
            record.connected = true;
        }
    }
    Apply({player});
}

std::string ControllersPage::DeviceOf(int player) {
    if (player < 0 || player >= Players::MaxPlayers) {
        return {};
    }
    const auto& setting = Settings::values.players.GetValue()[static_cast<std::size_t>(player)];
    const Common::ParamPackage param(setting.buttons[Settings::NativeButton::A]);
    const std::string engine = param.Get("engine", "");
    if (engine != "sdl" && engine != "joycon") {
        return {};
    }
    Common::ParamPackage device;
    device.Set("engine", engine);
    device.Set("guid", param.Get("guid", ""));
    device.Set("port", param.Get("port", 0));
    return device.Serialize();
}

bool ControllersPage::StartRumble(const std::string& device_params, qint64 duration,
                                  bool must_vibrate) {
    const Common::ParamPackage source(device_params);
    Common::ParamPackage params;
    params.Set("engine", source.Get("engine", ""));
    params.Set("guid", source.Get("guid", ""));
    params.Set("port", source.Get("port", 0));
    params.Set("output", true);
    const std::string key = params.Serialize();
    auto& rumble = rumbles[key];
    if (!rumble.device) {
        rumble.device = Common::Input::CreateOutputDevice(params);
    }
    // SDL accepts vibration on pads without a motor; asking the driver tests the pad once.
    if (!rumble.device || (must_vibrate && !rumble.device->IsVibrationEnabled())) {
        // A join buzz may still run on this device: stop it, nothing else will once it's gone.
        if (rumble.device) {
            rumble.device->SetVibration(StopVibration);
        }
        rumbles.erase(key);
        return false;
    }
    const qint64 now = clock.elapsed();
    // A search keeps going; a short buzz never cuts a search short.
    if (duration < 0 || rumble.until < 0) {
        rumble.until = -1;
    } else {
        rumble.until = std::max(rumble.until, now + duration);
    }
    rumble.resend = now + ResendMs;
    rumble.device->SetVibration(StrongVibration);
    return true;
}

void ControllersPage::StopRumble(const std::string& device_params) {
    const Common::ParamPackage source(device_params);
    Common::ParamPackage params;
    params.Set("engine", source.Get("engine", ""));
    params.Set("guid", source.Get("guid", ""));
    params.Set("port", source.Get("port", 0));
    params.Set("output", true);
    if (const auto it = rumbles.find(params.Serialize()); it != rumbles.end()) {
        if (it->second.device) {
            it->second.device->SetVibration(StopVibration);
        }
        rumbles.erase(it);
    }
}

void ControllersPage::ToggleFind() {
    if (!finding.empty()) {
        StopFind();
        return;
    }
    const std::string device = DeviceOf(selected);
    if (device.empty() ||
        !Settings::values.players.GetValue()[static_cast<std::size_t>(selected)].connected) {
        return;
    }
    // The search shows only once the controller really rumbles.
    if (!StartRumble(device, -1, true)) {
        return;
    }
    finding = device;
    finding_player = selected;
    update();
}

void ControllersPage::StopFind() {
    if (finding.empty()) {
        return;
    }
    StopRumble(finding);
    finding.clear();
    finding_player = -1;
    update();
}

bool ControllersPage::MapPad(int slot, const std::string& device_params,
                             InputCommon::InputSubsystem* input) {
    if (input == nullptr || slot < 0 || slot >= Players::MaxPlayers) {
        return false;
    }
    const Common::ParamPackage device(device_params);
    const auto buttons = input->GetButtonMappingForDevice(device);
    if (buttons.empty()) {
        return false;
    }
    const auto analogs = input->GetAnalogMappingForDevice(device);
    const auto motions = input->GetMotionMappingForDevice(device);
    auto& player = Settings::values.players.GetValue()[static_cast<std::size_t>(slot)];
    for (int i = 0; i < Settings::NativeButton::NumButtons; ++i) {
        const auto it = buttons.find(static_cast<Settings::NativeButton::Values>(i));
        player.buttons[static_cast<std::size_t>(i)] =
            it == buttons.end() ? std::string{} : it->second.Serialize();
    }
    for (int i = 0; i < Settings::NativeAnalog::NumAnalogs; ++i) {
        const auto it = analogs.find(static_cast<Settings::NativeAnalog::Values>(i));
        player.analogs[static_cast<std::size_t>(i)] =
            it == analogs.end() ? std::string{} : it->second.Serialize();
    }
    for (int i = 0; i < Settings::NativeMotion::NumMotions; ++i) {
        const auto it = motions.find(static_cast<Settings::NativeMotion::Values>(i));
        player.motions[static_cast<std::size_t>(i)] =
            it == motions.end() ? std::string{} : it->second.Serialize();
    }
    if (player.controller_type == Settings::ControllerType::Handheld ||
        player.controller_type == Settings::ControllerType::GameCube) {
        player.controller_type = Settings::ControllerType::ProController;
    }
    player.connected = true;
    return true;
}

void ControllersPage::MapKeyboard(int slot) {
    if (slot < 0 || slot >= Players::MaxPlayers) {
        return;
    }
    auto& player = Settings::values.players.GetValue()[static_cast<std::size_t>(slot)];
    if (!IsKeyboard(player)) {
        for (std::size_t i = 0; i < player.buttons.size(); ++i) {
            player.buttons[i] = DefaultKey(Players::BindingKind::Button, i);
        }
        for (std::size_t i = 0; i < player.analogs.size(); ++i) {
            player.analogs[i] = DefaultKey(Players::BindingKind::Analog, i);
        }
        for (std::size_t i = 0; i < player.motions.size(); ++i) {
            player.motions[i] = DefaultKey(Players::BindingKind::Motion, i);
        }
        if (player.controller_type == Settings::ControllerType::GameCube) {
            player.controller_type = Settings::ControllerType::ProController;
        }
    }
    // A player that already uses the keyboard keeps the keys set in Settings > Controls. Only
    // the handheld record is a handheld.
    if (player.controller_type == Settings::ControllerType::Handheld) {
        player.controller_type = Settings::ControllerType::ProController;
    }
    player.connected = true;
}

bool ControllersPage::ReleaseHandheld(Core::HID::HIDCore& hid) {
    auto& players = Settings::values.players.GetValue();
    auto& one = players[0];
    auto& handheld = players[Players::HandheldIndex];
    if (!one.connected || !handheld.connected) {
        return false;
    }
    if (one.controller_type == Settings::ControllerType::Handheld) {
        one.controller_type = Settings::ControllerType::ProController;
    }
    handheld.connected = false;
    for (const auto id : {Core::HID::NpadIdType::Handheld, Core::HID::NpadIdType::Player1}) {
        if (auto* controller = hid.GetEmulatedController(id)) {
            controller->ReloadFromSettings();
        }
    }
    return true;
}

void ControllersPage::Join(const std::string& device_params) {
    if (!editable || input == nullptr) {
        return;
    }
    // Player 1 goes to the first controller when it has none or only the keyboard; later ones take
    // the first free player, and the keyboard's place only when every player is taken. A player
    // whose keys share the mapping with a controller (B on a pad, a stick, motion) keeps it.
    auto& players = Settings::values.players.GetValue();
    const auto keyboard_only = [](const Settings::PlayerInput& player) {
        return IsKeyboard(player) && !Players::ReadsController(player);
    };
    int slot = -1;
    if (!players[0].connected || keyboard_only(players[0])) {
        slot = 0;
    }
    for (int i = 0; slot < 0 && i < Players::MaxPlayers; ++i) {
        if (!players[static_cast<std::size_t>(i)].connected) {
            slot = i;
        }
    }
    for (int i = 0; slot < 0 && i < Players::MaxPlayers; ++i) {
        if (keyboard_only(players[static_cast<std::size_t>(i)])) {
            slot = i;
        }
    }
    if (slot < 0 || !MapPad(slot, device_params, input)) {
        return;
    }
    picked = -1;
    selected = slot;
    action = -1;
    quiet_until = clock.elapsed() + 450;
    Sounds::Click();
    Apply({slot});
    StartRumble(device_params, JoinRumbleMs);
}

void ControllersPage::ConnectKeyboard(int player_index) {
    if (!editable || player_index < 0 || player_index >= Players::MaxPlayers) {
        return;
    }
    MapKeyboard(player_index);
    Sounds::Click();
    Apply({player_index});
}

void ControllersPage::PollPads() {
    const qint64 now = clock.elapsed();
    if (++pad_refresh_ticks >= 60) {
        pad_refresh_ticks = 0;
        pads->Refresh();
        // A controller unplugged during a search ends it. Only pads the reader lists (SDL and
        // Joy-Con) can be checked; others keep searching until stopped.
        if (!finding.empty()) {
            const Common::ParamPackage sought(finding);
            const std::string engine = sought.Get("engine", "");
            if (engine == "sdl" || engine == "joycon") {
                const auto listed = pads->Snapshot();
                const std::string guid = sought.Get("guid", "");
                const int port = sought.Get("port", 0);
                if (std::none_of(listed.begin(), listed.end(), [&](const PadReader::Pad& pad) {
                        return pad.guid == guid && pad.port == port;
                    })) {
                    StopFind();
                }
            }
        }
    }

    // Rumbles: sent again before the pad stops by itself, stopped when their time is up.
    for (auto it = rumbles.begin(); it != rumbles.end();) {
        Rumble& rumble = it->second;
        if (rumble.until >= 0 && now >= rumble.until) {
            rumble.device->SetVibration(StopVibration);
            it = rumbles.erase(it);
            continue;
        }
        if (now >= rumble.resend) {
            rumble.resend = now + ResendMs;
            rumble.device->SetVibration(StrongVibration);
        }
        ++it;
    }

    // A controller no connected player uses joins when it presses a button.
    const auto& players = Settings::values.players.GetValue();
    // A page fading out after Done takes no more joins (it has no focus policy by then).
    const bool allowed = editable && isVisible() && focusPolicy() != Qt::NoFocus &&
                         window()->isActiveWindow();
    // Any binding counts: the other Joy-Con of a pair, or motion read from a second controller.
    const auto used = [&players](const PadReader::Pad& pad) {
        const std::string port = std::to_string(pad.port);
        return std::any_of(players.begin(), players.end(), [&](const auto& player) {
            return player.connected &&
                   Players::UsesController(player, pad.guid, pad.guid2, port);
        });
    };
    const auto snapshot = pads->Snapshot();
    for (const auto& pad : snapshot) {
        // A Joy-Con pair is listed besides each of its Joy-Cons, on the same guid and port as one.
        const std::string key = pad.guid + '|' + pad.guid2 + '|' + std::to_string(pad.port);
        const u64 before = pad_buttons.contains(key) ? pad_buttons[key] : pad.buttons;
        pad_buttons[key] = pad.buttons;
        const u64 pressed = pad.buttons & ~before;
        if (!pads_primed || pressed == 0 || !allowed || pad.params.empty() || used(pad)) {
            continue;
        }
        // A Joy-Con of a free pair joins as the pair, which reads the same press.
        if (const auto* pair = PadReader::PairOf(pad, snapshot); pair != nullptr && !used(*pair)) {
            continue;
        }
        // `players` is the live list, so the next pad is checked against the new player.
        Join(pad.params);
    }
    pads_primed = true;
}

void ControllersPage::ClickCard(int card) {
    if (card < 0) {
        return;
    }
    action = -1;
    if (picked >= 0) {
        // Another player swaps with the selected one; the same player again lets it go.
        selected = card;
        Pick(card);
        return;
    }
    selected = card;
    if (editable) {
        Pick(card); // Selected and ready to swap; the buttons below act on it too.
    } else {
        Sounds::Click();
        update();
    }
}

void ControllersPage::RunAction(int index) {
    Sounds::Click();
    if (static_cast<Action>(index) != Action::Done) {
        picked = -1;
    }
    switch (static_cast<Action>(index)) {
    case Action::Connection:
        ToggleConnection(selected);
        break;
    case Action::Settings:
        emit InputSettingsRequested();
        break;
    case Action::Find:
        ToggleFind();
        break;
    case Action::Done:
        StopFind();
        emit Closed();
        break;
    case Action::Count:
        break;
    }
}

bool ControllersPage::event(QEvent* event) {
    // Escape closes this page rather than leaving full screen.
    if (event->type() == QEvent::ShortcutOverride &&
        static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        event->accept();
        return true;
    }
    return QWidget::event(event);
}

void ControllersPage::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Tab || event->key() == Qt::Key_Backtab) {
        event->accept(); // Taken here, so it never reaches what is behind and moves the focus.
        return;
    }
    focus_player = -1;
    const int count = static_cast<int>(Action::Count);
    const int before = selected * 8 + action;
    const bool activate = event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter ||
                          event->key() == Qt::Key_Space;
    if (activate && (event->isAutoRepeat() || clock.elapsed() < quiet_until)) {
        // The button that just joined a controller, or a held key repeating (the one that opened
        // this page, say): one press, one action.
        event->accept();
        return;
    }
    if (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right ||
        event->key() == Qt::Key_Up || event->key() == Qt::Key_Down) {
        pointer_aim = false;
    }
    if (activate && pointer_aim && !event->spontaneous() &&
        (hover_card >= 0 || hover_action >= 0)) {
        // The pointer's A (or Enter with the mouse on something) works like a click there.
        if (hover_card >= 0) {
            ClickCard(hover_card);
        } else {
            action = hover_action;
            RunAction(hover_action);
        }
        update();
        event->accept();
        return;
    }
    switch (event->key()) {
    case Qt::Key_Left:
        if (action >= 0) {
            action = std::max(0, action - 1);
        } else if (selected % Columns > 0) {
            --selected;
        }
        break;
    case Qt::Key_Right:
        if (action >= 0) {
            action = std::min(count - 1, action + 1);
        } else if (selected % Columns < Columns - 1) {
            ++selected;
        }
        break;
    case Qt::Key_Up:
        if (action >= 0) {
            action = -1;
        } else if (selected >= Columns) {
            selected -= Columns;
        }
        break;
    case Qt::Key_Down:
        if (selected < Columns && action < 0) {
            selected += Columns;
        } else {
            action = std::max(action, 0);
        }
        break;
    case Qt::Key_PageUp:
        Shift(-1);
        break;
    case Qt::Key_PageDown:
        Shift(+1);
        break;
    case Qt::Key_Delete:
        ToggleConnection(selected);
        break;
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        if (action >= 0) {
            RunAction(action);
        } else if (event->spontaneous() && picked < 0 &&
                   !Settings::values.players.GetValue()[static_cast<std::size_t>(selected)]
                        .connected) {
            // Enter on the keyboard itself connects a free player as the keyboard.
            ConnectKeyboard(selected);
        } else {
            Pick(selected);
        }
        break;
    case Qt::Key_Escape:
    case Qt::Key_Backspace:
        // A held key's repeat backs out of nothing: the press itself may have closed a layer.
        if (event->isAutoRepeat()) {
            break;
        }
        if (picked >= 0) {
            picked = -1;
        } else {
            StopFind();
            emit Closed();
        }
        break;
    default:
        // Typing on the keyboard joins it like a controller press: as the selected player when
        // that one is free, else as the first free player when no one uses the keyboard yet.
        if (event->spontaneous() && editable && !event->text().trimmed().isEmpty() &&
            !event->isAutoRepeat()) {
            const auto& players = Settings::values.players.GetValue();
            int slot = -1;
            if (action < 0 && !players[static_cast<std::size_t>(selected)].connected) {
                slot = selected;
            } else if (std::none_of(players.begin(), players.begin() + Players::MaxPlayers,
                                    [](const auto& p) { return p.connected && IsKeyboard(p); })) {
                for (int i = 0; i < Players::MaxPlayers; ++i) {
                    if (!players[static_cast<std::size_t>(i)].connected) {
                        slot = i;
                        break;
                    }
                }
            }
            if (slot >= 0) {
                selected = slot;
                action = -1;
                ConnectKeyboard(slot);
                event->accept();
                return;
            }
        }
        QWidget::keyPressEvent(event);
        return;
    }
    if (selected * 8 + action != before) {
        Sounds::Hover();
    }
    update();
    event->accept();
}

void ControllersPage::leaveEvent(QEvent* event) {
    QWidget::leaveEvent(event);
    hover_card = -1;
    hover_action = -1;
    pointer_aim = false;
    update();
}

void ControllersPage::mouseMoveEvent(QMouseEvent* event) {
    // Hovering only lights a player or button up; the controller's A (or a click) presses it.
    focus_player = event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    const QPoint pos = Canvas::Map(this, event->position());
    const int card = CardAt(pos);
    const int a = card >= 0 ? -1 : ActionAt(pos);
    if (card != hover_card || a != hover_action) {
        if (card >= 0 || a >= 0) {
            Sounds::Hover();
        }
        hover_card = card;
        hover_action = a;
        update();
    }
    if (card >= 0 || a >= 0) {
        pointer_aim = true;
    }
    setCursor(card >= 0 || a >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
}

void ControllersPage::mousePressEvent(QMouseEvent* event) {
    const QPoint pos = Canvas::Map(this, event->position());
    if (event->button() == Qt::RightButton) {
        StopFind();
        emit Closed();
        return;
    }
    if (event->button() != Qt::LeftButton) {
        return;
    }
    if (clock.elapsed() < quiet_until) {
        return;
    }
    focus_player = event->spontaneous() ? 0 : property("channelPointerPlayer").toInt();
    if (const int card = CardAt(pos); card >= 0) {
        ClickCard(card);
    } else if (const int a = ActionAt(pos); a >= 0) {
        action = a;
        RunAction(a);
        update();
    }
}

void ControllersPage::paintEvent(QPaintEvent*) {
    QPainter p(this);
    Canvas::Begin(p, this);
    p.setRenderHint(QPainter::Antialiasing);
    Art::PaintBackdrop(p, Canvas::Rect(this));

    p.setPen(Theme::Ink());
    p.setFont(Theme::Font(28, 750));
    p.drawText(QRectF(0, 28, Canvas::Width(this), 40), Qt::AlignCenter, tr("Controllers"));
    p.setPen(Theme::InkSoft());
    p.setFont(Theme::Font(14, 550));
    const QString hint = !editable ? tr("Close the game to rearrange players.")
                         : picked >= 0
                             ? tr("Player %1 selected: pick another player to swap, or use the "
                                  "buttons below. B lets go.")
                                   .arg(picked + 1)
                             : tr("Press a button on a controller to join. Click a player to "
                                  "select it; Enter on a free player connects the keyboard.");
    p.drawText(QRectF(0, 68, Canvas::Width(this), 24), Qt::AlignCenter, hint);

    const auto& players = Settings::values.players.GetValue();
    const QColor focus_color =
        focus_player >= 0 ? Theme::PlayerColor(focus_player) : Theme::Focus();
    for (int i = 0; i < Players::MaxPlayers; ++i) {
        const auto& player = players[static_cast<std::size_t>(i)];
        const bool active = player.connected;
        const QColor color = Theme::PlayerColor(i);
        const bool focus = action < 0 && i == selected;
        const bool is_picked = i == picked;
        const bool hovered = !focus && i == hover_card;
        const bool searching = i == finding_player;
        QRectF r = CardRect(i);
        if (focus) {
            r.adjust(-4, -4, 4, 4);
        }
        // Players without a controller stay as soft grey boxes; active ones carry their colour.
        QColor fill = Theme::Glass();
        QColor edge = active ? color : Theme::GlassEdge();
        if (!active) {
            fill = Theme::Light() ? QColor(0xe6, 0xea, 0xf0, 210) : QColor(0x30, 0x33, 0x3a, 150);
        }
        if (is_picked) {
            edge = Theme::Ink();
        } else if (focus) {
            edge = focus_color;
        } else if (hovered) {
            // Under the pointer: lit, but not selected until clicked.
            edge = focus_color;
            edge.setAlpha(140);
        }
        Theme::PaintGlass(p, r, 20, fill, edge,
                          focus || is_picked ? 4.0 : hovered ? 2.5 : active ? 2.5 : 1.2);
        if (searching) {
            // The controller being searched for: a pulsing ring while it rumbles.
            const qreal pulse = 0.5 + 0.5 * std::sin(clock.elapsed() / 160.0);
            QColor ring = color;
            ring.setAlpha(static_cast<int>(90 + 140 * pulse));
            p.save();
            p.setPen(QPen(ring, 3));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(r.adjusted(-8, -8, 8, 8), 26, 26);
            p.restore();
            update();
        }

        p.setPen(active ? color : Theme::InkSoft());
        p.setFont(Theme::Font(18, 800));
        const QRectF title(r.left() + 20, r.top() + 12, r.width() - 40, 34);
        p.drawText(title, Qt::AlignLeft | Qt::AlignVCenter, tr("Player %1").arg(i + 1));
        if (is_picked) {
            p.setPen(Theme::Ink());
            p.drawText(title, Qt::AlignRight | Qt::AlignVCenter, tr("Swap"));
        }
        const QRectF pad(r.left() + r.width() * 0.12, r.top() + 54, r.width() * 0.76,
                         r.height() * 0.44);
        if (!active) {
            // No outline for a free slot, only a quiet note.
            p.setPen(Theme::InkSoft());
            p.setFont(Theme::Font(14, 600));
            p.drawText(pad, Qt::AlignCenter, tr("No controller"));
            continue;
        }
        PaintDevice(p, pad, player.controller_type, IsKeyboard(player), Theme::Ink());
        p.setPen(Theme::Ink());
        p.setFont(Theme::Font(15, 700));
        const QRectF line1(r.left() + 14, pad.bottom() + 8, r.width() - 28, 22);
        p.drawText(line1, Qt::AlignCenter,
                   IsKeyboard(player) ? tr("Keyboard") : TypeName(player.controller_type));
        p.setPen(Theme::InkSoft());
        p.setFont(Theme::Font(13, 550));
        const QString detail = tr("%1 · pointer by %2")
                                   .arg(DeviceName(player),
                                        HasMotion(player) ? tr("gyro") : tr("stick"));
        p.drawText(QRectF(r.left() + 14, line1.bottom() + 2, r.width() - 28, 20), Qt::AlignCenter,
                   p.fontMetrics().elidedText(detail, Qt::ElideRight,
                                              static_cast<int>(r.width() - 28)));
    }

    const auto& selected_player = players[static_cast<std::size_t>(selected)];
    for (int i = 0; i < static_cast<int>(Action::Count); ++i) {
        const QRectF r = ActionRect(i);
        const bool focus = i == action;
        const bool hovered = !focus && i == hover_action;
        const bool can_find = !finding.empty() ||
                              (selected_player.connected && !DeviceOf(selected).empty());
        const bool enabled = (editable || static_cast<Action>(i) != Action::Connection) &&
                             (static_cast<Action>(i) != Action::Find || can_find);
        QColor edge = focus ? focus_color : Theme::GlassEdge();
        if (hovered) {
            edge = focus_color;
            edge.setAlpha(140);
        }
        Theme::PaintGlass(p, r, r.height() / 2, Theme::Glass(), edge,
                          focus ? 4.0 : hovered ? 2.5 : 1.5);
        QString label;
        switch (static_cast<Action>(i)) {
        case Action::Connection:
            label = selected_player.connected ? tr("Disconnect P%1").arg(selected + 1)
                                              : tr("Connect P%1").arg(selected + 1);
            break;
        case Action::Settings:
            label = tr("Button mapping");
            break;
        case Action::Find:
            label = finding.empty() ? tr("Find") : tr("Stop searching");
            break;
        case Action::Done:
            label = tr("Done");
            break;
        case Action::Count:
            break;
        }
        p.setPen(enabled ? Theme::Ink() : Theme::InkSoft());
        p.setFont(Theme::Font(16, 700));
        p.drawText(r, Qt::AlignCenter, label);
    }
}

} // namespace Channel
