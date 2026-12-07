// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <utility>

#include <QCoreApplication>
#include <QPointer>
#include <QTimer>

#include "common/common_types.h"
#include "common/input.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "lichii/channel/own_sticks.h"

namespace Channel::OwnSticks {

namespace {

constexpr std::size_t Records = Players::HandheldIndex + 1;
constexpr std::size_t Sticks = Settings::NativeAnalog::NumAnalogs;
constexpr int RefreshMs = 250;

// A stick that doesn't move for its player as the emulated one does. Of a stick made from buttons,
// only this player's parts are read, each through an input device of its own, in StickParts'
// order: another player's are never pressed here. A stick on another player's controller has
// none, so it never moves.
struct Stick {
    std::array<std::unique_ptr<Common::Input::InputDevice>, 5> parts;
    // What it was built from: the stick's binding, and which parts are another player's (a bit
    // each, in StickParts' order). A rebuild that leaves both keeps the modifier's latch.
    std::string binding;
    u64 theirs = 0;
    // The emulated controller's input generation the latch follows: one made again since (a
    // reload) made its stick again too, with the modifier off.
    u64 generation = 0;
    float modifier_scale = 0.5f;
    // The modifier as the emulated stick has it when it is mapped with toggle (stick_from_buttons'
    // UpdateModButtonStatus): each press turns it on or off. ModifierOn, and ModifierHeld while
    // the press that last turned it is held. Read() keeps it.
    u32 modifier_latch = 0;
};

constexpr u32 ModifierOn = 1;
constexpr u32 ModifierHeld = 2;

using Table = std::array<std::array<std::unique_ptr<Stick>, Sticks>, Records>;

struct State {
    // Guards `table` for Read, which asks the input engines for buttons under it. Never held while
    // input devices are made or let go: an input engine calls Read while it holds its callback
    // lock, which making or letting go of a device takes.
    std::mutex mutex;
    Table table;
    // GUI thread only: the records the table was built from.
    std::optional<std::array<Settings::PlayerInput, 10>> seen;
    // The application's: gone with it, should a last user let go after.
    QPointer<QTimer> timer;
    std::size_t users = 0;
    // The emulated controllers, set (under `mutex`) by Use before any stick is built.
    Core::HID::HIDCore* hid_core = nullptr;
};

// Never destroyed: the input engines are gone by then.
State& GetState() {
    static State* const state = new State;
    return *state;
}

// How many times record `record`'s emulated controller made its input devices again.
u64 Generation(const Core::HID::HIDCore* hid_core, std::size_t record) {
    const auto* controller = hid_core ? hid_core->GetEmulatedControllerByIndex(record) : nullptr;
    return controller ? controller->GetInputGeneration() : 0;
}

bool SameBindings(const Settings::PlayerInput& a, const Settings::PlayerInput& b) {
    return a.connected == b.connected && a.buttons == b.buttons && a.analogs == b.analogs &&
           a.motions == b.motions;
}

Table Build(const std::array<Settings::PlayerInput, 10>& players,
            const Core::HID::HIDCore* hid_core) {
    constexpr std::size_t a = Settings::NativeButton::A;
    constexpr std::array<const char*, 5> names{"up", "down", "left", "right", "modifier"};
    Table table;
    for (std::size_t record = 0; record < Records; ++record) {
        const int player = record == Players::HandheldIndex ? 0 : static_cast<int>(record);
        for (std::size_t s = 0; s < Sticks; ++s) {
            const std::string& binding = players[record].analogs[s];
            if (!Players::HasParam(binding, "engine", "analog_from_button")) {
                if (Players::InputReadsOthersPad(players, player, binding, a)) {
                    table[record][s] = std::make_unique<Stick>();
                }
                continue;
            }
            const Players::StickParts others =
                Players::OthersStickParts(players, player, binding, a);
            if (!Players::AnyPart(others)) {
                continue;
            }
            auto stick = std::make_unique<Stick>();
            const Common::ParamPackage params(binding);
            stick->modifier_scale = params.Get("modifier_scale", 0.5f);
            const std::array<bool, 5> theirs{others.up, others.down, others.left, others.right,
                                             others.modifier};
            stick->binding = binding;
            stick->generation = Generation(hid_core, record);
            for (std::size_t p = 0; p < theirs.size(); ++p) {
                stick->theirs |= theirs[p] ? u64{1} << p : u64{0};
            }
            for (std::size_t p = 0; p < names.size(); ++p) {
                const std::string input = params.Get(names[p], "");
                if (theirs[p] || input.empty() || input == "[empty]") {
                    continue;
                }
                // Read() asks it for the button (ReadButton), so it needs no callback.
                stick->parts[p] = Common::Input::CreateInputDeviceFromString(input);
            }
            table[record][s] = std::move(stick);
        }
    }
    return table;
}

void Release() {
    State& state = GetState();
    if (--state.users > 0) {
        return;
    }
    if (state.timer) {
        state.timer->stop();
    }
    state.seen.reset();
    Table old;
    {
        std::scoped_lock<std::mutex> lock{state.mutex};
        std::swap(old, state.table);
    }
}

} // namespace

std::shared_ptr<void> Use(Core::HID::HIDCore& hid_core) {
    State& state = GetState();
    {
        std::scoped_lock<std::mutex> lock{state.mutex};
        state.hid_core = &hid_core;
    }
    if (state.users++ == 0) {
        if (state.timer.isNull()) {
            state.timer = new QTimer(QCoreApplication::instance());
            state.timer->setInterval(RefreshMs);
            QObject::connect(state.timer, &QTimer::timeout, [] { Refresh(); });
        }
        state.timer->start();
    }
    Refresh();
    return std::shared_ptr<void>(nullptr, [](void*) { Release(); });
}

void Refresh() {
    State& state = GetState();
    if (state.users == 0) {
        return;
    }
    const auto& players = Settings::values.players.GetValue();
    if (state.seen &&
        std::equal(players.begin(), players.end(), state.seen->begin(), SameBindings)) {
        return;
    }
    state.seen = players;
    Table table = Build(players, state.hid_core);
    {
        std::scoped_lock<std::mutex> lock{state.mutex};
        // A stick built from what it was built from before keeps its modifier's latch: the
        // emulated stick keeps its own when another player's mapping changes. Not when its
        // controller was reloaded since (Settings, a game starting or closing): that made the
        // emulated stick again, with the modifier off.
        for (std::size_t record = 0; record < Records; ++record) {
            for (std::size_t s = 0; s < Sticks; ++s) {
                const auto& old = state.table[record][s];
                const auto& now = table[record][s];
                if (old && now && old->binding == now->binding && old->theirs == now->theirs &&
                    old->generation == now->generation) {
                    now->modifier_latch = old->modifier_latch;
                }
            }
        }
        std::swap(table, state.table);
    }
    // The old table goes here, outside the lock: see State::mutex.
}

std::optional<Players::OwnStick> Read(std::size_t record, std::size_t stick) {
    if (record >= Records || stick >= Sticks) {
        return std::nullopt;
    }
    State& state = GetState();
    std::scoped_lock<std::mutex> lock{state.mutex};
    Stick* const entry = state.table[record][stick].get();
    if (entry == nullptr) {
        return std::nullopt;
    }
    // A reload with the records unchanged makes the emulated stick again too, without a rebuild
    // here: the modifier starts off with it.
    if (const u64 generation = Generation(state.hid_core, record);
        generation != entry->generation) {
        entry->generation = generation;
        entry->modifier_latch = 0;
    }
    Players::StickParts pressed;
    const std::array<bool*, 5> fields{&pressed.up, &pressed.down, &pressed.left, &pressed.right,
                                      &pressed.modifier};
    for (std::size_t p = 0; p < fields.size(); ++p) {
        // As the input engine holds it now, which may be ahead of the callbacks it is delivering
        // on another thread. A part that isn't a button stays released, as the emulated stick has
        // it; like it, only the modifier may be inverted.
        const auto& device = entry->parts[p];
        const auto button = device ? device->ReadButton() : std::nullopt;
        if (!button) {
            continue;
        }
        const bool down = p == 4 && button->inverted ? !button->value : button->value;
        if (p != 4 || !button->toggle) {
            *fields[p] = down;
            if (p == 4) {
                entry->modifier_latch = 0;
            }
            continue;
        }
        u32& latch = entry->modifier_latch;
        if (down && (latch & ModifierHeld) == 0) {
            latch = ((latch & ModifierOn) ^ ModifierOn) | ModifierHeld;
        } else if (!down) {
            latch &= ~ModifierHeld;
        }
        *fields[p] = (latch & ModifierOn) != 0;
    }
    return Players::OwnButtonStick(pressed, {}, entry->modifier_scale);
}

ControllerNavigation::StickReader ForNavigation(Core::HID::HIDCore& hid_core) {
    return [use = Use(hid_core)](std::size_t record,
                                 std::size_t stick) -> std::optional<Common::Input::StickStatus> {
        const auto own = Read(record, stick);
        if (!own) {
            return std::nullopt;
        }
        Common::Input::StickStatus status{};
        status.x.value = own->x;
        status.y.value = own->y;
        status.left = own->left;
        status.right = own->right;
        status.up = own->up;
        status.down = own->down;
        return status;
    };
}

} // namespace Channel::OwnSticks
