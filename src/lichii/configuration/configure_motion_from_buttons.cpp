// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include <QCloseEvent>
#include <QDialogButtonBox>
#include <QEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include "input_common/drivers/keyboard.h"
#include "input_common/drivers/mouse.h"
#include "input_common/helpers/motion_from_buttons.h"
#include "input_common/input_poller.h"
#include "input_common/main.h"
#include "lichii/bootmanager.h"
#include "lichii/configuration/configure_input_player.h"
#include "lichii/configuration/configure_motion_from_buttons.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/theme.h"

namespace {

constexpr std::array<const char*, 4> kDirectionKeys{{
    "up",
    "down",
    "left",
    "right",
}};

constexpr int kCaptureTimeoutMs = 4000;
constexpr int kPollIntervalMs = 25;

} // namespace

ConfigureMotionFromButtons::ConfigureMotionFromButtons(
    QWidget* parent, InputCommon::InputSubsystem* input_subsystem_,
    const Common::ParamPackage& current_param, ParamFormatter formatter_)
    : Spotlight::Dialog(parent), input_subsystem{input_subsystem_},
      formatter{std::move(formatter_)}, original_param{current_param},
      timeout_timer{std::make_unique<QTimer>(this)}, poll_timer{std::make_unique<QTimer>(this)} {
    setWindowTitle(tr("Directional Motion Keys"));
    SetIcon(QStringLiteral("keyboard"), Spotlight::Color::Accent());
    SetSubtitle(tr("Simulate controller tilting with four keys"));
    // Run ahead of Spotlight::Dialog's chrome event filter so desktop left-clicks reach capture.
    installEventFilter(this);

    if (current_param.Get("engine", "") == "motion_from_button") {
        for (std::size_t i = 0; i < Count; ++i) {
            const Common::ParamPackage dir_param{current_param.Get(kDirectionKeys[i], "")};
            if (dir_param.Has("engine")) {
                direction_params[i] = dir_param;
            }
        }
    }

    const float raw_angle =
        current_param.Get("tilt_angle", InputCommon::MotionFromButton::DefaultTiltAngleDegrees);
    const float initial_angle = std::isfinite(raw_angle)
                                    ? std::clamp(raw_angle,
                                                 InputCommon::MotionFromButton::MinTiltAngleDegrees,
                                                 InputCommon::MotionFromButton::MaxTiltAngleDegrees)
                                    : InputCommon::MotionFromButton::DefaultTiltAngleDegrees;
    const float raw_speed = current_param.Get(
        "tilt_speed", InputCommon::MotionFromButton::DefaultTiltSpeedDegreesPerSec);
    const float initial_speed =
        std::isfinite(raw_speed)
            ? std::clamp(raw_speed, InputCommon::MotionFromButton::MinTiltSpeedDegreesPerSec,
                         InputCommon::MotionFromButton::MaxTiltSpeedDegreesPerSec)
            : InputCommon::MotionFromButton::DefaultTiltSpeedDegreesPerSec;

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(16);

    auto* grid = new QGridLayout();
    grid->setHorizontalSpacing(16);
    grid->setVerticalSpacing(10);

    const std::array<QString, Count> labels{{
        tr("Tilt Forward (Up)"),
        tr("Tilt Backward (Down)"),
        tr("Tilt Left"),
        tr("Tilt Right"),
    }};

    for (std::size_t i = 0; i < Count; ++i) {
        auto* label = new QLabel(labels[i], this);
        auto* button = new InputBindingButton(this);
        button->setMinimumWidth(140);
        button->setContextMenuPolicy(Qt::CustomContextMenu);
        direction_buttons[i] = button;

        connect(button, &QPushButton::clicked, this, [this, i] { BeginCapture(i); });
        connect(button, &QPushButton::customContextMenuRequested, this,
                [this, i, button](const QPoint& pos) {
                    if (active_direction != Count) {
                        FinishCapture({}, true);
                    }
                    Spotlight::Menu menu;
                    menu.addAction(
                        Spotlight::Icon(QStringLiteral("x"), Spotlight::Color::MenuInk(), 16),
                        tr("Clear"), [this, i] {
                            if (direction_params[i].Has("engine")) {
                                direction_params[i] = {};
                                bindings_modified = true;
                            }
                            UpdateLabels();
                        });
                    menu.exec(button->mapToGlobal(pos));
                });

        grid->addWidget(label, static_cast<int>(i), 0);
        grid->addWidget(button, static_cast<int>(i), 1);
    }

    auto* angle_label = new QLabel(tr("Tilt Angle"), this);
    tilt_angle_spin = new QSpinBox(this);
    tilt_angle_spin->setRange(static_cast<int>(InputCommon::MotionFromButton::MinTiltAngleDegrees),
                              static_cast<int>(InputCommon::MotionFromButton::MaxTiltAngleDegrees));
    tilt_angle_spin->setValue(static_cast<int>(std::lround(initial_angle)));
    initial_angle_value = tilt_angle_spin->value();
    tilt_angle_spin->setSuffix(tr("\u00B0"));
    grid->addWidget(angle_label, static_cast<int>(Count), 0);
    grid->addWidget(tilt_angle_spin, static_cast<int>(Count), 1);

    auto* speed_label = new QLabel(tr("Tilt Speed"), this);
    tilt_speed_spin = new QSpinBox(this);
    tilt_speed_spin->setRange(
        static_cast<int>(InputCommon::MotionFromButton::MinTiltSpeedDegreesPerSec),
        static_cast<int>(InputCommon::MotionFromButton::MaxTiltSpeedDegreesPerSec));
    tilt_speed_spin->setValue(static_cast<int>(std::lround(initial_speed)));
    initial_speed_value = tilt_speed_spin->value();
    tilt_speed_spin->setSuffix(tr("\u00B0/s"));
    grid->addWidget(speed_label, static_cast<int>(Count) + 1, 0);
    grid->addWidget(tilt_speed_spin, static_cast<int>(Count) + 1, 1);

    layout->addLayout(grid);

    auto* hint = new QLabel(
        tr("Click a direction to bind a key or button. Press Escape to cancel. "
           "Right-click a direction to clear it."),
        this);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto* footer = new QHBoxLayout();
    auto* clear_all = new QPushButton(tr("Clear All"), this);
    connect(clear_all, &QPushButton::clicked, this, [this] { ClearAll(); });
    footer->addWidget(clear_all);
    footer->addStretch(1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        FinishCapture({}, true);
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, [this] {
        FinishCapture({}, true);
        reject();
    });
    footer->addWidget(buttons);
    layout->addLayout(footer);

    connect(timeout_timer.get(), &QTimer::timeout, this, [this] { FinishCapture({}, true); });
    connect(poll_timer.get(), &QTimer::timeout, this, [this] {
        if (active_direction == Count || input_subsystem == nullptr) {
            return;
        }
        const Common::ParamPackage params = input_subsystem->GetNextInput();
        if (params.Has("engine")) {
            FinishCapture(params, false);
        }
    });

    UpdateLabels();
}

ConfigureMotionFromButtons::~ConfigureMotionFromButtons() {
    FinishCapture({}, true);
}

Common::ParamPackage ConfigureMotionFromButtons::GetMotionParam() const {
    bool any_bound = false;
    for (const auto& dir_param : direction_params) {
        if (dir_param.Has("engine")) {
            any_bound = true;
            break;
        }
    }
    if (!any_bound) {
        if (original_param.Get("engine", "") != "motion_from_button") {
            return original_param;
        }
        return {};
    }

    Common::ParamPackage param{
        {"engine", "motion_from_button"},
    };
    param.Set("tilt_angle", static_cast<float>(tilt_angle_spin->value()));
    param.Set("tilt_speed", static_cast<float>(tilt_speed_spin->value()));
    for (std::size_t i = 0; i < Count; ++i) {
        if (direction_params[i].Has("engine")) {
            param.Set(kDirectionKeys[i], direction_params[i].Serialize());
        }
    }
    return param;
}

bool ConfigureMotionFromButtons::HasChanges() const {
    bool any_bound = false;
    for (const auto& dir_param : direction_params) {
        if (dir_param.Has("engine")) {
            any_bound = true;
            break;
        }
    }
    if (!any_bound) {
        return original_param.Get("engine", "") == "motion_from_button";
    }
    if (bindings_modified || original_param.Get("engine", "") != "motion_from_button") {
        return true;
    }
    return tilt_angle_spin->value() != initial_angle_value ||
           tilt_speed_spin->value() != initial_speed_value;
}

bool ConfigureMotionFromButtons::eventFilter(QObject* watched, QEvent* event) {
    if (watched == this && active_direction != Count && event != nullptr) {
        if (event->type() == QEvent::MouseButtonPress) {
            mousePressEvent(static_cast<QMouseEvent*>(event));
            return true;
        }
        if (event->type() == QEvent::MouseButtonRelease) {
            mouseReleaseEvent(static_cast<QMouseEvent*>(event));
            return true;
        }
    }
    return Spotlight::Dialog::eventFilter(watched, event);
}

void ConfigureMotionFromButtons::closeEvent(QCloseEvent* event) {
    FinishCapture({}, true);
    event->accept();
}

void ConfigureMotionFromButtons::mousePressEvent(QMouseEvent* event) {
    if (active_direction == Count || event == nullptr) {
        Spotlight::Dialog::mousePressEvent(event);
        return;
    }
    event->accept();
    if (input_subsystem != nullptr && input_subsystem->GetMouse() != nullptr) {
        const auto button = GRenderWindow::QtButtonToMouseButton(event->button());
        if (button != InputCommon::MouseButton::Undefined) {
            if (last_pressed_mouse_button.has_value() && *last_pressed_mouse_button != button) {
                input_subsystem->GetMouse()->ReleaseButton(*last_pressed_mouse_button);
            }
            last_pressed_mouse_button = button;
            input_subsystem->GetMouse()->PressButton(0, 0, button);
            input_subsystem->GetMouse()->NotifyChanged();
        }
    }
}

void ConfigureMotionFromButtons::mouseReleaseEvent(QMouseEvent* event) {
    if (active_direction == Count || event == nullptr) {
        if (last_pressed_mouse_button.has_value() && input_subsystem != nullptr &&
            input_subsystem->GetMouse() != nullptr) {
            input_subsystem->GetMouse()->ReleaseButton(*last_pressed_mouse_button);
            input_subsystem->GetMouse()->NotifyChanged();
            last_pressed_mouse_button.reset();
        }
        Spotlight::Dialog::mouseReleaseEvent(event);
        return;
    }
    event->accept();
    if (input_subsystem != nullptr && input_subsystem->GetMouse() != nullptr) {
        const auto button = GRenderWindow::QtButtonToMouseButton(event->button());
        if (button != InputCommon::MouseButton::Undefined) {
            input_subsystem->GetMouse()->ReleaseButton(button);
            input_subsystem->GetMouse()->NotifyChanged();
            if (last_pressed_mouse_button == button) {
                last_pressed_mouse_button.reset();
            }
        }
    }
}

void ConfigureMotionFromButtons::keyPressEvent(QKeyEvent* event) {
    if (active_direction == Count || event == nullptr) {
        Spotlight::Dialog::keyPressEvent(event);
        return;
    }
    if (event->key() == Qt::Key_Escape) {
        FinishCapture({}, true);
        event->accept();
        return;
    }
    event->accept();
    if (input_subsystem != nullptr && input_subsystem->GetKeyboard() != nullptr) {
        last_pressed_key = event->key();
        input_subsystem->GetKeyboard()->PressKey(event->key());
    }
}

void ConfigureMotionFromButtons::keyReleaseEvent(QKeyEvent* event) {
    if (event == nullptr) {
        return;
    }
    if (input_subsystem != nullptr && input_subsystem->GetKeyboard() != nullptr &&
        event->key() != 0) {
        input_subsystem->GetKeyboard()->ReleaseKey(event->key());
        if (last_pressed_key == event->key()) {
            last_pressed_key = 0;
        }
    }
    Spotlight::Dialog::keyReleaseEvent(event);
}

bool ConfigureMotionFromButtons::focusNextPrevChild(bool next) {
    if (active_direction != Count) {
        return false;
    }
    return Spotlight::Dialog::focusNextPrevChild(next);
}

void ConfigureMotionFromButtons::BeginCapture(std::size_t direction_index) {
    if (direction_index >= Count || input_subsystem == nullptr) {
        return;
    }
    if (active_direction != Count) {
        FinishCapture({}, true);
    }

    active_direction = direction_index;
    auto* button = direction_buttons[direction_index];
    button->setText(tr("[waiting]"));
    button->SetWaiting(true);
    button->setFocus();

    input_subsystem->BeginMapping(InputCommon::Polling::InputType::Button);
    grabKeyboard();
    grabMouse();
    timeout_timer->start(kCaptureTimeoutMs);
    poll_timer->start(kPollIntervalMs);
}

void ConfigureMotionFromButtons::FinishCapture(const Common::ParamPackage& params, bool abort) {
    if (active_direction == Count) {
        return;
    }

    timeout_timer->stop();
    poll_timer->stop();
    if (last_pressed_key != 0 && input_subsystem != nullptr &&
        input_subsystem->GetKeyboard() != nullptr) {
        input_subsystem->GetKeyboard()->ReleaseKey(last_pressed_key);
        last_pressed_key = 0;
    }
    if (last_pressed_mouse_button.has_value() && input_subsystem != nullptr &&
        input_subsystem->GetMouse() != nullptr) {
        input_subsystem->GetMouse()->ReleaseButton(*last_pressed_mouse_button);
        input_subsystem->GetMouse()->NotifyChanged();
        last_pressed_mouse_button.reset();
    }
    if (input_subsystem != nullptr) {
        input_subsystem->StopMapping();
    }
    releaseKeyboard();
    releaseMouse();

    const std::size_t direction_index = active_direction;
    active_direction = Count;
    direction_buttons[direction_index]->SetWaiting(false);

    if (!abort && params.Has("engine")) {
        direction_params[direction_index] = params;
        bindings_modified = true;
    }
    UpdateLabels();
}

void ConfigureMotionFromButtons::UpdateLabels() {
    for (std::size_t i = 0; i < Count; ++i) {
        if (!direction_params[i].Has("engine")) {
            direction_buttons[i]->setText(tr("[not set]"));
        } else if (formatter) {
            direction_buttons[i]->setText(formatter(direction_params[i]));
        } else {
            direction_buttons[i]->setText(
                QString::fromStdString(direction_params[i].Get("engine", "")));
        }
    }
}

void ConfigureMotionFromButtons::ClearAll() {
    FinishCapture({}, true);
    for (auto& dir_param : direction_params) {
        if (dir_param.Has("engine")) {
            dir_param = {};
            bindings_modified = true;
        }
    }
    UpdateLabels();
}
