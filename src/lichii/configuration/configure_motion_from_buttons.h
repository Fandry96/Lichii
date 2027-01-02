// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <optional>

#include "common/param_package.h"
#include "input_common/drivers/mouse.h"
#include "lichii/spotlight/dialog.h"

class InputBindingButton;
class QCloseEvent;
class QEvent;
class QKeyEvent;
class QMouseEvent;
class QSpinBox;
class QTimer;

namespace InputCommon {
class InputSubsystem;
}

class ConfigureMotionFromButtons final : public Spotlight::Dialog {
public:
    using ParamFormatter = std::function<QString(const Common::ParamPackage&)>;

    explicit ConfigureMotionFromButtons(QWidget* parent,
                                        InputCommon::InputSubsystem* input_subsystem_,
                                        const Common::ParamPackage& current_param,
                                        ParamFormatter formatter_);
    ~ConfigureMotionFromButtons() override;

    [[nodiscard]] Common::ParamPackage GetMotionParam() const;
    [[nodiscard]] bool HasChanges() const;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    bool focusNextPrevChild(bool next) override;

private:
    enum Direction : std::size_t {
        Up = 0,
        Down = 1,
        Left = 2,
        Right = 3,
        Count = 4,
    };

    void BeginCapture(std::size_t direction_index);
    void FinishCapture(const Common::ParamPackage& params, bool abort);
    void UpdateLabels();
    void ClearAll();

    InputCommon::InputSubsystem* input_subsystem;
    ParamFormatter formatter;
    Common::ParamPackage original_param;
    std::array<Common::ParamPackage, Count> direction_params{};
    std::array<InputBindingButton*, Count> direction_buttons{};
    QSpinBox* tilt_angle_spin{};
    QSpinBox* tilt_speed_spin{};
    int initial_angle_value{};
    int initial_speed_value{};
    bool bindings_modified{};
    std::unique_ptr<QTimer> timeout_timer;
    std::unique_ptr<QTimer> poll_timer;
    std::size_t active_direction{Count};
    int last_pressed_key{};
    std::optional<InputCommon::MouseButton> last_pressed_mouse_button{};
};
