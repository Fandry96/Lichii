// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cmath>

// Maths of the Channel pointers, free of Qt so it can be unit-tested: gyro to screen motion,
// smoothing, dead zone, clamping, recentring and the stick fallback.
namespace Channel::Pointer {

struct Vec {
    float x = 0;
    float y = 0;
};

struct Tuning {
    // Pixels per radian of controller rotation, scaled by the window's shorter side.
    float gyro_sensitivity = 1.6f;
    // Pixels per second at full stick tilt, scaled by the window's shorter side.
    float stick_speed = 1.1f;
    // Rotation below this rate (radians per second) is treated as hand tremor.
    float gyro_dead_zone = 0.02f;
    // Stick tilt below this fraction is ignored.
    float stick_dead_zone = 0.18f;
    // Weight of the newest sample in the low-pass filter, 0..1.
    float smoothing = 0.55f;
};

// Removes the dead zone and rescales what remains so motion starts smoothly from zero.
[[nodiscard]] inline float DeadZone(float value, float zone) {
    const float magnitude = std::abs(value);
    if (magnitude <= zone) {
        return 0.0f;
    }
    const float scaled = (magnitude - zone) / (1.0f - std::min(zone, 0.99f));
    return std::copysign(scaled, value);
}

// Gyro rates are in radians per second around the controller's axes. Yaw (turning left/right)
// moves the pointer horizontally, pitch (tilting up/down) vertically. Positive yaw is a turn to
// the left, so it moves the pointer left; positive pitch tilts the front up, moving it up.
[[nodiscard]] inline Vec GyroDelta(float yaw_rate, float pitch_rate, float dt, float screen_size,
                                   const Tuning& tuning = {}) {
    const float yaw = std::abs(yaw_rate) <= tuning.gyro_dead_zone ? 0.0f : yaw_rate;
    const float pitch = std::abs(pitch_rate) <= tuning.gyro_dead_zone ? 0.0f : pitch_rate;
    const float scale = tuning.gyro_sensitivity * screen_size * dt;
    return {-yaw * scale, -pitch * scale};
}

// Stick values are -1..1 with up positive; screen y grows downwards.
[[nodiscard]] inline Vec StickDelta(float stick_x, float stick_y, float dt, float screen_size,
                                    const Tuning& tuning = {}) {
    const float length = std::sqrt(stick_x * stick_x + stick_y * stick_y);
    if (length <= tuning.stick_dead_zone) {
        return {};
    }
    const float strength = DeadZone(std::min(length, 1.0f), tuning.stick_dead_zone);
    // A gentle curve gives fine control near the centre.
    const float speed = strength * strength * tuning.stick_speed * screen_size * dt;
    return {stick_x / length * speed, -stick_y / length * speed};
}

// One-pole low-pass filter over successive deltas.
[[nodiscard]] inline Vec Smooth(Vec previous, Vec next, const Tuning& tuning = {}) {
    const float a = std::clamp(tuning.smoothing, 0.0f, 1.0f);
    return {previous.x + (next.x - previous.x) * a, previous.y + (next.y - previous.y) * a};
}

[[nodiscard]] inline Vec Clamp(Vec position, float width, float height) {
    return {std::clamp(position.x, 0.0f, std::max(0.0f, width - 1)),
            std::clamp(position.y, 0.0f, std::max(0.0f, height - 1))};
}

[[nodiscard]] inline Vec Centre(float width, float height) {
    return {width / 2, height / 2};
}

// Where a new player's pointer appears: spread across the middle so pointers don't overlap.
[[nodiscard]] inline Vec StartPosition(int player, float width, float height) {
    const int column = player % 4;
    const int row = player / 4;
    return {width * (0.2f + 0.2f * static_cast<float>(column)),
            height * (0.42f + 0.16f * static_cast<float>(row))};
}

// One step of a pointer: the gyro moves it when the controller has one, the stick otherwise
// (or as well, for fine nudges). Returns the new position and the filtered delta.
struct Step {
    Vec position;
    Vec velocity;
};

[[nodiscard]] inline Step Advance(Vec position, Vec velocity, bool has_gyro, float yaw_rate,
                                  float pitch_rate, float stick_x, float stick_y, float dt,
                                  float width, float height, const Tuning& tuning = {}) {
    const float size = std::min(width, height);
    Vec raw = StickDelta(stick_x, stick_y, dt, size, tuning);
    if (has_gyro) {
        const Vec gyro = GyroDelta(yaw_rate, pitch_rate, dt, size, tuning);
        raw.x += gyro.x;
        raw.y += gyro.y;
    }
    const Vec filtered = Smooth(velocity, raw, tuning);
    return {Clamp({position.x + filtered.x, position.y + filtered.y}, width, height), filtered};
}

// The pointer layer reads input only while Lichii's own screens are in front: never while a game
// runs. Emulation states as the layer sees them.
enum class EmulationState { Stopped, Running, Paused, Suspended };

[[nodiscard]] constexpr bool PointersActive(EmulationState state) {
    return state != EmulationState::Running;
}

} // namespace Channel::Pointer
