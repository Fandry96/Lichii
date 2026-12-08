// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Channel {

// The arguments Lichii is started again with after a home screen change (Restart now): the ones
// this instance was started with, without the program, less what opens content or acts once at
// start. Kept: Qt's own options (-platform, -style and the others QApplication takes) and
// Lichii's options for how it runs (-c, -d, -f, -i, -m, -n, -s, -x, --display). Left out: the
// game (a path, -g, anything after "--"), -p and the game's arguments, -qlaunch, -hlaunch,
// -setup, the NUP jobs, -h and -v, and -u (the user may have switched user since, and the choice
// is saved). `args` must be as given, before QApplication takes its own options out. They are read
// as the instance read them: Qt's options and their values first, wherever they are (as main's
// WithoutQtArguments takes them out), then what is left as Core::ParseLaunchParams reads it, a long
// option by its full name or an unambiguous beginning of one.
inline std::vector<std::string> RestartArguments(const std::vector<std::string>& args) {
    static constexpr std::array<std::string_view, 16> qt_with_value{
        "-platform", "-platformpluginpath", "-platformtheme", "-plugin", "-qwindowgeometry",
        "-geometry", "-qwindowtitle",       "-title",         "-qwindowicon", "-icon",
        "-session",  "-display",            "-name",          "-style",  "-stylesheet",
        "-qmljsdebugger"};
    static constexpr std::array<std::string_view, 6> qt_flags{
        "-reverse", "-testability", "-nograb", "-dograb", "-sync", "-widgetcount"};
    // Optional: a value only after "=" in the long form; the short form always takes one.
    enum class Value { None, Required, Optional };
    struct Option {
        std::string_view name;
        char short_name;
        Value value;
        bool keep;
        bool takes_next; // The parser reads the token after it too (-p, -x).
    };
    // As Core::ParseLaunchParams reads them.
    static constexpr std::array<Option, 25> options{{
        {"debug", 'd', Value::Required, true, false},
        {"config", 'c', Value::Required, true, false},
        {"fullscreen", 'f', Value::None, true, false},
        {"help", 'h', Value::None, false, false},
        {"game", 'g', Value::Required, false, false},
        {"multiplayer", 'm', Value::Required, true, false},
        {"program", 'p', Value::Optional, false, true},
        {"user", 'u', Value::Required, false, false},
        {"version", 'v', Value::None, false, false},
        {"input-profile", 'i', Value::Required, true, false},
        {"null-render", 'n', Value::None, true, false},
        {"singlecore", 's', Value::None, true, false},
        {"filter", 'x', Value::None, true, true},
        {"pack-nup", 0, Value::Required, false, false},
        {"unpack-nup", 0, Value::Required, false, false},
        {"edit-nup", 0, Value::Required, false, false},
        {"display", 0, Value::Required, true, false},
        {"nup-name", 0, Value::Required, false, false},
        {"nup-icon", 0, Value::Required, false, false},
        {"nup-version", 0, Value::Required, false, false},
        {"nup-publisher", 0, Value::Required, false, false},
        {"clear-nup-name", 0, Value::None, false, false},
        {"clear-nup-icon", 0, Value::None, false, false},
        {"clear-nup-version", 0, Value::None, false, false},
        {"clear-nup-publisher", 0, Value::None, false, false},
    }};
    const auto contains = [](const auto& list, std::string_view name) {
        return std::find(list.begin(), list.end(), name) != list.end();
    };

    // What is kept, by where it was in `args`.
    std::vector<std::pair<std::size_t, std::string>> kept;
    // Qt reads its options with one dash or two, a value after "=" or as the next token, before
    // Core reads anything: they're kept whatever comes before or after them.
    std::vector<std::size_t> rest;
    for (std::size_t q = 0; q < args.size(); ++q) {
        std::string_view name = args[q];
        if (name.starts_with("--")) {
            name.remove_prefix(1);
        }
        const std::size_t equals = name.find('=');
        if (contains(qt_flags, name)) {
            kept.emplace_back(q, args[q]);
            continue;
        }
        if (contains(qt_with_value, name.substr(0, equals))) {
            kept.emplace_back(q, args[q]);
            if (equals == std::string_view::npos && q + 1 < args.size()) {
                ++q;
                kept.emplace_back(q, args[q]);
            }
            continue;
        }
        rest.push_back(q);
    }

    std::size_t i = 0;
    const auto keep = [&](std::string token) { kept.emplace_back(rest[i], std::move(token)); };
    // The token after an option: kept with it, or left out with it.
    const auto take_next = [&](bool keep_it) {
        if (i + 1 < rest.size()) {
            ++i;
            if (keep_it) {
                keep(args[rest[i]]);
            }
        }
    };
    for (; i < rest.size(); ++i) {
        const std::string& arg = args[rest[i]];
        if (arg == "--") {
            break; // Only paths follow.
        }
        if (arg.size() < 2 || arg[0] != '-') {
            continue; // A game to start.
        }
        if (arg == "-hlaunch" || arg == "-qlaunch" || arg == "-setup") {
            continue;
        }
        const std::size_t equals = arg.find('=');
        if (arg.starts_with("--")) {
            const std::string_view long_name = std::string_view{arg}.substr(2, equals - 2);
            // The full name, else the only option whose name begins so. A beginning several
            // names share is rejected by the parser, which reads nothing more of it.
            const Option* option = nullptr;
            for (const Option& o : options) {
                if (o.name == long_name) {
                    option = &o;
                    break;
                }
            }
            if (option == nullptr && !long_name.empty()) {
                const auto begins = [&](const Option& o) { return o.name.starts_with(long_name); };
                const auto matches = std::count_if(options.begin(), options.end(), begins);
                if (matches > 1) {
                    continue;
                }
                if (matches == 1) {
                    option = &*std::find_if(options.begin(), options.end(), begins);
                }
            }
            if (option == nullptr) {
                keep(arg); // Not one of Lichii's: passed on as it came.
                continue;
            }
            if (option->keep) {
                keep(arg);
            }
            if (option->value == Value::Required && equals == std::string::npos) {
                take_next(option->keep);
            }
            if (option->takes_next) {
                take_next(option->keep);
            }
            continue;
        }
        // Short options, possibly several in one token ("-fn"), the last with its value.
        std::string shorts = "-";
        bool value_next = false;
        bool value_kept = false;
        bool next_too = false;
        bool next_kept = false;
        for (std::size_t c = 1; c < arg.size(); ++c) {
            const auto it = std::find_if(options.begin(), options.end(),
                                         [&](const Option& o) { return o.short_name == arg[c]; });
            if (it == options.end()) {
                shorts += arg[c]; // Not one of Lichii's.
                continue;
            }
            if (it->value == Value::None) {
                if (it->keep) {
                    shorts += arg[c];
                }
                if (it->takes_next) {
                    next_too = true;
                    next_kept = it->keep;
                }
                continue;
            }
            // The rest of the token is the value, else the next token is.
            if (it->keep) {
                shorts += arg.substr(c);
            }
            value_next = c + 1 == arg.size();
            value_kept = it->keep;
            if (it->takes_next) {
                next_too = true;
                next_kept = it->keep;
            }
            break;
        }
        if (shorts.size() > 1) {
            keep(shorts);
        }
        if (value_next) {
            take_next(value_kept);
        }
        if (next_too) {
            take_next(next_kept);
        }
    }
    std::sort(kept.begin(), kept.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::string> out;
    out.reserve(kept.size());
    for (auto& [index, token] : kept) {
        out.push_back(std::move(token));
    }
    return out;
}

} // namespace Channel
