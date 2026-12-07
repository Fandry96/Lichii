// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Player slot rules of the Controllers page, over any array of player records with a
// `connected` flag (Settings::PlayerInput in the app, a small struct in tests).
namespace Channel::Players {

inline constexpr int MaxPlayers = 8;
// The handheld's record in Settings::values.players. While player 1 plays on the handheld,
// Settings > Controls keeps player 1 disconnected and the handheld connected.
inline constexpr std::size_t HandheldIndex = 8;

// Swaps two players' whole records (profile, mapping, controller type and connection), which
// moves a controller to another player number. Returns false and changes nothing for a bad index.
template <typename Player, std::size_t N>
constexpr bool Swap(std::array<Player, N>& players, int a, int b) {
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    if (a < 0 || b < 0 || a >= limit || b >= limit || a == b) {
        return false;
    }
    std::swap(players[static_cast<std::size_t>(a)], players[static_cast<std::size_t>(b)]);
    return true;
}

// Moves player `from` one step left (-1) or right (+1); the neighbour takes its place.
template <typename Player, std::size_t N>
constexpr int Shift(std::array<Player, N>& players, int from, int direction) {
    const int to = from + (direction < 0 ? -1 : 1);
    return Swap(players, from, to) ? to : from;
}

// Disconnects a player. Player 1 may be disconnected too; the game then sees no controller until
// one is connected again.
template <typename Player, std::size_t N>
constexpr bool Disconnect(std::array<Player, N>& players, int index) {
    if (index < 0 || index >= std::min<int>(MaxPlayers, static_cast<int>(N)) ||
        !players[static_cast<std::size_t>(index)].connected) {
        return false;
    }
    players[static_cast<std::size_t>(index)].connected = false;
    return true;
}

// The first player slot without a controller, where a newly seen controller is offered; -1 if
// all eight are taken.
template <typename Player, std::size_t N>
constexpr int FirstFreeSlot(const std::array<Player, N>& players) {
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    for (int i = 0; i < limit; ++i) {
        if (!players[static_cast<std::size_t>(i)].connected) {
            return i;
        }
    }
    return -1;
}

// The player that a controller several records may map acts for: the first connected record that
// maps it owns it, in the order player 1, the handheld (player 1 too, so 0), then players 2 to 8.
// -1 when no connected record maps it. `maps` says whether a record maps the controller.
template <typename Player, std::size_t N, typename Maps>
constexpr int OwnerOf(const std::array<Player, N>& players, const Maps& maps) {
    const auto owns = [&](std::size_t index) {
        return index < N && players[index].connected && maps(players[index]);
    };
    if (owns(0) || owns(HandheldIndex)) {
        return 0;
    }
    const int limit = std::min<int>(MaxPlayers, static_cast<int>(N));
    for (int i = 1; i < limit; ++i) {
        if (owns(static_cast<std::size_t>(i))) {
            return i;
        }
    }
    return -1;
}

// Whether a serialized binding ("engine:sdl,port:0,guid:abc,button:1") holds `key` with exactly
// `value`.
constexpr bool HasParam(std::string_view binding, std::string_view key, std::string_view value) {
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        const std::string_view part = binding.substr(start, end - start);
        if (part.size() == key.size() + 1 + value.size() && part.substr(0, key.size()) == key &&
            part[key.size()] == ':' && part.substr(key.size() + 1) == value) {
            return true;
        }
        start = end + 1;
    }
    return false;
}

// The value of `key` in a serialized binding, or an empty view when it has none.
constexpr std::string_view ParamValue(std::string_view binding, std::string_view key) {
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        const std::string_view part = binding.substr(start, end - start);
        if (part.size() > key.size() && part.substr(0, key.size()) == key &&
            part[key.size()] == ':') {
            return part.substr(key.size() + 1);
        }
        start = end + 1;
    }
    return {};
}

// Whether a serialized binding reads a game controller, through SDL or the Joy-Con driver.
constexpr bool IsPadBinding(std::string_view binding) {
    return HasParam(binding, "engine", "sdl") || HasParam(binding, "engine", "joycon");
}

// A binding nested in another as a parameter value, with ParamPackage's escapes undone: "$0" is
// ':', "$1" is ',' and "$2" is '$'.
inline std::string Unescape(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char next = i + 1 < value.size() ? value[i + 1] : '\0';
        if (value[i] == '$' && next >= '0' && next <= '2') {
            out += next == '0' ? ':' : next == '1' ? ',' : '$';
            ++i;
        } else {
            out += value[i];
        }
    }
    return out;
}

// Whether `reads` holds for a binding or, for a stick made from buttons ("analog_from_button", as
// Settings > Controls maps a stick to buttons), for any of its directions or its modifier.
template <typename Reads>
bool AnyInput(std::string_view binding, const Reads& reads) {
    if (!HasParam(binding, "engine", "analog_from_button")) {
        return reads(binding);
    }
    constexpr std::array<std::string_view, 5> parts{"up", "down", "left", "right", "modifier"};
    return std::any_of(parts.begin(), parts.end(), [&](std::string_view part) {
        const std::string input = Unescape(ParamValue(binding, part));
        return reads(std::string_view{input});
    });
}

// Whether any binding of a player record (buttons, sticks, motion) reads the game controller with
// this guid and port through SDL or the Joy-Con driver. Either Joy-Con of a pair counts: the
// drivers list a pair as one device with the second Joy-Con's guid as `guid2`, on the same port,
// besides each Joy-Con on its own.
template <typename Player>
bool UsesController(const Player& player, std::string_view guid, std::string_view guid2,
                    std::string_view port) {
    const auto uses = [&](const std::string& binding) {
        return AnyInput(binding, [&](std::string_view input) {
            return IsPadBinding(input) && HasParam(input, "port", port) &&
                   (HasParam(input, "guid", guid) ||
                    (!guid2.empty() && HasParam(input, "guid", guid2)));
        });
    };
    return std::any_of(player.buttons.begin(), player.buttons.end(), uses) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), uses) ||
           std::any_of(player.motions.begin(), player.motions.end(), uses);
}

// Whether any binding of a player record reads a game controller.
template <typename Player>
bool ReadsController(const Player& player) {
    const auto pad = [](const std::string& binding) { return AnyInput(binding, IsPadBinding); };
    return std::any_of(player.buttons.begin(), player.buttons.end(), pad) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), pad) ||
           std::any_of(player.motions.begin(), player.motions.end(), pad);
}

// Whether a player record binds anything at all (buttons, sticks, motion). Settings writes an
// empty binding as "" or "[empty]".
template <typename Player>
bool HasBindings(const Player& player) {
    const auto bound = [](const std::string& binding) {
        return !binding.empty() && binding != "[empty]";
    };
    return std::any_of(player.buttons.begin(), player.buttons.end(), bound) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), bound) ||
           std::any_of(player.motions.begin(), player.motions.end(), bound);
}

// Whether a player record plays on the keyboard: A on a key, or A unbound and another button on a
// key. `a` is A's index in `buttons`.
template <typename Player>
bool OnKeyboard(const Player& player, std::size_t a) {
    const auto key = [](const std::string& binding) {
        return HasParam(binding, "engine", "keyboard");
    };
    const std::string& a_binding = player.buttons[a];
    if (key(a_binding)) {
        return true;
    }
    return (a_binding.empty() || a_binding == "[empty]") &&
           std::any_of(player.buttons.begin(), player.buttons.end(), key);
}

// Whether a binding reads a game controller (itself, or a direction of a stick made from buttons)
// that a binding of `other` reads too.
template <typename Player>
bool ReadsSharedPad(std::string_view binding, const Player& other) {
    return AnyInput(binding, [&other](std::string_view input) {
        return IsPadBinding(input) &&
               UsesController(other, ParamValue(input, "guid"), {}, ParamValue(input, "port"));
    });
}

// Whether a binding of `player` reads a game controller that a binding of `other` reads too.
template <typename Player>
bool SharesController(const Player& player, const Player& other) {
    const auto shared = [&other](const std::string& binding) {
        return ReadsSharedPad(binding, other);
    };
    return std::any_of(player.buttons.begin(), player.buttons.end(), shared) ||
           std::any_of(player.analogs.begin(), player.analogs.end(), shared) ||
           std::any_of(player.motions.begin(), player.motions.end(), shared);
}

// The player a game controller (its guid and port) acts for: the first connected record, in
// OwnerOf's order, whose A reads it, else the first with another binding that reads it. -1 when
// no connected record reads it. `a` is A's index in `buttons`.
template <typename Player, std::size_t N>
int PadOwner(const std::array<Player, N>& players, std::string_view guid, std::string_view port,
             std::size_t a) {
    const int by_a = OwnerOf(players, [&](const Player& player) {
        const std::string& binding = player.buttons[a];
        return IsPadBinding(binding) && HasParam(binding, "guid", guid) &&
               HasParam(binding, "port", port);
    });
    if (by_a >= 0) {
        return by_a;
    }
    return OwnerOf(players,
                   [&](const Player& player) { return UsesController(player, guid, {}, port); });
}

// Whether one input (a button, axis or motion of one device, not a stick made from buttons) reads
// a game controller that acts for another player than `player` (PadOwner).
template <typename Player, std::size_t N>
bool InputReadsOthersPad(const std::array<Player, N>& players, int player, std::string_view input,
                         std::size_t a) {
    if (!IsPadBinding(input)) {
        return false;
    }
    const int owner = PadOwner(players, ParamValue(input, "guid"), ParamValue(input, "port"), a);
    return owner >= 0 && owner != player;
}

// The parts of a stick made from buttons that read a game controller acting for another player
// (InputReadsOthersPad): each direction, and the modifier. None for any other binding.
struct StickParts {
    bool up = false;
    bool down = false;
    bool left = false;
    bool right = false;
    bool modifier = false;
};

template <typename Player, std::size_t N>
StickParts OthersStickParts(const std::array<Player, N>& players, int player,
                            std::string_view stick, std::size_t a) {
    StickParts parts;
    if (!HasParam(stick, "engine", "analog_from_button")) {
        return parts;
    }
    const auto others = [&](std::string_view part) {
        const std::string input = Unescape(ParamValue(stick, part));
        return InputReadsOthersPad(players, player, input, a);
    };
    parts.up = others("up");
    parts.down = others("down");
    parts.left = others("left");
    parts.right = others("right");
    parts.modifier = others("modifier");
    return parts;
}

// Whether a binding of player `player`'s record reads a game controller that acts for another
// player (PadOwner): what it reads is that player's, so it acts for this one on no route. A stick
// made from buttons does when every direction it sets does: one on this player's own keys or pad
// still moves it, for the directions OthersStickParts leaves to it.
template <typename Player, std::size_t N>
bool ReadsOthersPad(const std::array<Player, N>& players, int player, std::string_view binding,
                    std::size_t a) {
    if (!HasParam(binding, "engine", "analog_from_button")) {
        return InputReadsOthersPad(players, player, binding, a);
    }
    bool set = false;
    for (const std::string_view part : {"up", "down", "left", "right"}) {
        const std::string input = Unescape(ParamValue(binding, part));
        if (input.empty() || input == "[empty]") {
            continue;
        }
        if (!InputReadsOthersPad(players, player, input, a)) {
            return false;
        }
        set = true;
    }
    return set;
}

// A direction of a stick, as the controller navigation reports which one sent a key.
enum class StickDirection { Up, Down, Left, Right };

// Whether a key a stick sent for `direction` acts for player `player`: the stick's binding for that
// direction doesn't read another player's controller. The navigation moves a stick made from
// buttons with a part there by this player's parts alone (OwnButtonStick), so another player's
// part neither sends a key for this one nor holds one back.
template <typename Player, std::size_t N>
bool StickKeyActs(const std::array<Player, N>& players, int player, std::string_view stick,
                  StickDirection direction, std::size_t a) {
    if (!HasParam(stick, "engine", "analog_from_button")) {
        return !InputReadsOthersPad(players, player, stick, a);
    }
    const StickParts parts = OthersStickParts(players, player, stick, a);
    return !(direction == StickDirection::Up     ? parts.up
             : direction == StickDirection::Down ? parts.down
             : direction == StickDirection::Left ? parts.left
                                                 : parts.right);
}

// Whether any part of a stick made from buttons is set in `parts`.
constexpr bool AnyPart(const StickParts& parts) {
    return parts.up || parts.down || parts.left || parts.right || parts.modifier;
}

// How far the emulated stick made from buttons moves without its modifier.
inline constexpr float ButtonStickRange = 32766.0f / 32767.0f;

// A stick's position (each axis -1 to 1) and the directions it holds.
struct OwnStick {
    float x = 0.0f;
    float y = 0.0f;
    bool up = false;
    bool down = false;
    bool left = false;
    bool right = false;
};

// Where a stick made from buttons points when only this player's parts move it: the directions and
// modifier pressed (`pressed`) that aren't on another player's controller (`others`). It moves as
// the emulated stick would with no other parts: opposite directions cancel, a diagonal points at
// 45 degrees, it reaches ButtonStickRange or, with the modifier, `modifier_scale`, and it holds a
// direction past half way.
inline OwnStick OwnButtonStick(const StickParts& pressed, const StickParts& others,
                               float modifier_scale) {
    bool right = pressed.right && !others.right;
    bool left = pressed.left && !others.left;
    bool up = pressed.up && !others.up;
    bool down = pressed.down && !others.down;
    if (right && left) {
        right = left = false;
    }
    if (up && down) {
        up = down = false;
    }
    OwnStick stick;
    if (!(right || left || up || down)) {
        return stick;
    }
    float length = pressed.modifier && !others.modifier ? modifier_scale : ButtonStickRange;
    if ((right || left) && (up || down)) {
        length *= std::sqrt(0.5f);
    }
    stick.x = right ? length : left ? -length : 0.0f;
    stick.y = up ? length : down ? -length : 0.0f;
    stick.right = stick.x > 0.5f;
    stick.left = stick.x < -0.5f;
    stick.up = stick.y > 0.5f;
    stick.down = stick.y < -0.5f;
    return stick;
}

// Whether `record` acts for player `player` through any binding: one that is set and doesn't
// read a controller another player owns (ReadsOthersPad), such as a key. A record mapped only to
// an earlier player's controller doesn't.
template <typename Player, std::size_t N>
bool ActsFor(const std::array<Player, N>& players, int player, const Player& record,
             std::size_t a) {
    const auto acts = [&](const std::string& binding) {
        return !binding.empty() && binding != "[empty]" &&
               !ReadsOthersPad(players, player, binding, a);
    };
    return std::any_of(record.buttons.begin(), record.buttons.end(), acts) ||
           std::any_of(record.analogs.begin(), record.analogs.end(), acts) ||
           std::any_of(record.motions.begin(), record.motions.end(), acts);
}

// Which list of a player record a binding is in.
enum class BindingKind { Button, Analog, Motion };

// A serialized binding with `key` set to `value` (an escaped nested binding, say): replaced in
// place, or added at the end. An empty `value` takes the key out.
inline std::string WithParam(std::string_view binding, std::string_view key,
                             std::string_view value) {
    std::string out;
    bool found = false;
    const auto add = [&out](std::string_view text) {
        out.append(out.empty() ? "" : ",").append(text);
    };
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        const std::string_view part = binding.substr(start, end - start);
        start = end + 1;
        if (part.size() <= key.size() || part.substr(0, key.size()) != key ||
            part[key.size()] != ':') {
            add(part);
        } else if (!found && !value.empty()) {
            add(std::string(key) + ':' + std::string(value));
            found = true;
        }
    }
    if (!found && !value.empty()) {
        add(std::string(key) + ':' + std::string(value));
    }
    return out;
}

// A stick made from buttons with each direction and modifier that reads a controller `other`
// reads taken from `keys` (a stick made from keys); its other parts and settings stay.
template <typename Player>
std::string WithoutSharedParts(std::string_view stick, std::string_view keys,
                               const Player& other) {
    std::string out(stick);
    for (const std::string_view part : {"up", "down", "left", "right", "modifier"}) {
        if (ReadsSharedPad(Unescape(ParamValue(out, part)), other)) {
            out = WithParam(out, part, ParamValue(keys, part));
        }
    }
    return out;
}

// Replaces every binding of `player` that reads a game controller a binding of `other` reads too
// with `make(kind, index)`; of a stick made from buttons, only the shared directions and modifier,
// which are dropped when the replacement has none of its own.
// The player's other bindings (keys, or a controller `other` doesn't read) stay as they are.
template <typename Player, typename Make>
void ReplaceShared(Player& player, const Player& other, const Make& make) {
    const auto replace = [&](auto& bindings, BindingKind kind) {
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            auto& binding = bindings[i];
            if (!ReadsSharedPad(binding, other)) {
                continue;
            }
            auto keys = make(kind, i);
            if (!HasParam(binding, "engine", "analog_from_button")) {
                binding = std::move(keys);
                continue;
            }
            // A stick made from buttons keeps the parts no one else reads. The shared ones take
            // the replacement's parts, or go when it has none (unmapped, say).
            const bool key_stick = HasParam(keys, "engine", "analog_from_button");
            std::string kept =
                WithoutSharedParts(binding, key_stick ? std::string_view{keys} : "", other);
            const auto has_part = [&kept](std::string_view part) {
                const std::string input = Unescape(ParamValue(kept, part));
                return !input.empty() && input != "[empty]";
            };
            const bool any = has_part("up") || has_part("down") || has_part("left") ||
                             has_part("right") || has_part("modifier");
            binding = any ? std::move(kept) : std::move(keys);
        }
    };
    replace(player.buttons, BindingKind::Button);
    replace(player.analogs, BindingKind::Analog);
    replace(player.motions, BindingKind::Motion);
}

// A binding (a serialized parameter list such as "engine:sdl,port:0,button:1") as a value, so
// two that mean the same compare equal: empty however it is written ("" or "[empty]"), and its
// parameters in one order whatever order they were saved in. Escaped separators stay escaped.
inline std::string CanonicalBinding(std::string_view binding) {
    if (binding.empty() || binding == "[empty]") {
        return {};
    }
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    while (start <= binding.size()) {
        const std::size_t end = std::min(binding.find(',', start), binding.size());
        parts.push_back(binding.substr(start, end - start));
        start = end + 1;
    }
    std::sort(parts.begin(), parts.end());
    std::string result;
    for (const auto part : parts) {
        if (!result.empty()) {
            result += ',';
        }
        result += part;
    }
    return result;
}

} // namespace Channel::Players
