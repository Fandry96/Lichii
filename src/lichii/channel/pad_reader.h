// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Common::Input {
class InputDevice;
}
namespace InputCommon {
class InputSubsystem;
}

namespace Channel {

// Reads every connected game controller (SDL and Joy-Con drivers) directly, whether or not it is
// mapped to a player, so any pad with a gyro (DualSense, DualShock 4, Pro Controller...) can point
// and navigate on the Channel home.
class PadReader {
public:
    struct Pad {
        std::string guid;
        std::string guid2; // A Joy-Con pair: the second Joy-Con's guid. Empty otherwise.
        int port = 0;
        std::string params; // The device as the input subsystem lists it, serialized.
        bool has_gyro = false;
        float yaw = 0;   // Turns per second, positive turning left.
        float pitch = 0; // Turns per second, positive tilting the front up.
        float left_x = 0, left_y = 0, right_x = 0, right_y = 0; // -1..1, up positive.
        u64 buttons = 0; // Bits laid out like Core::HID::NpadButton.
    };

    explicit PadReader(InputCommon::InputSubsystem* input);
    ~PadReader();

    // Looks for controllers plugged in or removed; cheap enough to call about once a second.
    void Refresh();
    // Lets go of every controller; Refresh finds them again.
    void Clear();
    std::vector<Pad> Snapshot() const;

    // The pair device in `pads` that holds `pad` when `pad` is one Joy-Con of a listed pair, or
    // nullptr.
    static const Pad* PairOf(const Pad& pad, const std::vector<Pad>& pads);

private:
    struct Device;

    InputCommon::InputSubsystem* input;
    mutable std::mutex mutex;
    std::vector<std::unique_ptr<Device>> devices;
    std::vector<std::string> keys;
};

} // namespace Channel
