// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <map>
#include <numeric>
#include <vector>

// Order of the games on the Channel home, free of Qt so it can be unit-tested.
namespace Channel::Order {

// Returns the indices of `paths` in display order, top left first.
// - by_recent: most recently played first (the order of `recent`, newest first), then the rest by
//   title. Otherwise all by title.
// - The game being played (or suspended), `current`, always comes first.
// title_less(a, b) compares the titles of games a and b.
template <typename Str, typename TitleLess>
[[nodiscard]] std::vector<int> Arrange(const std::vector<Str>& paths, const std::vector<Str>& recent,
                                       const Str& current, bool by_recent, TitleLess title_less) {
    std::vector<int> order(paths.size());
    std::iota(order.begin(), order.end(), 0);
    const auto rank = [&](int index) -> int {
        const auto& path = paths[static_cast<std::size_t>(index)];
        if (current != Str{} && path == current) {
            return -1;
        }
        if (!by_recent) {
            return static_cast<int>(recent.size());
        }
        const auto it = std::find(recent.begin(), recent.end(), path);
        return it == recent.end() ? static_cast<int>(recent.size())
                                  : static_cast<int>(it - recent.begin());
    };
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        const int ra = rank(a);
        const int rb = rank(b);
        if (ra != rb) {
            return ra < rb;
        }
        return title_less(a, b);
    });
    return order;
}

// Order after the player rearranged the tiles: `pinned` (the game being played or suspended, else
// the last played one) first, then the games in the order of `custom`, then any game not in it
// by title. `custom` may hold `blank` entries: empty places the player moved games around. They
// come back as -1 at the same places, and empty places at the end (or at the start, with no
// pinned game) are dropped.
template <typename Str, typename TitleLess>
[[nodiscard]] std::vector<int> ArrangeWithGaps(const std::vector<Str>& paths,
                                               const std::vector<Str>& custom, const Str& pinned,
                                               const Str& blank, TitleLess title_less) {
    std::vector<int> out;
    std::vector<bool> used(paths.size(), false);
    // Where each path is, in order, so a repeated path takes its next copy: indexed once.
    std::map<Str, std::vector<std::size_t>> where;
    for (std::size_t i = paths.size(); i-- > 0;) {
        where[paths[i]].push_back(i); // Backwards, so the first copy is at the back.
    }
    const auto take = [&](const Str& path) {
        const auto it = where.find(path);
        if (it == where.end()) {
            return false;
        }
        while (!it->second.empty()) {
            const std::size_t i = it->second.back();
            it->second.pop_back();
            if (!used[i]) {
                used[i] = true;
                out.push_back(static_cast<int>(i));
                return true;
            }
        }
        return false;
    };
    const bool has_pinned = pinned != Str{} && take(pinned);
    for (const auto& entry : custom) {
        if (entry == blank) {
            out.push_back(-1);
        } else {
            take(entry);
        }
    }
    std::vector<int> rest;
    for (std::size_t i = 0; i < paths.size(); ++i) {
        if (!used[i]) {
            rest.push_back(static_cast<int>(i));
        }
    }
    std::stable_sort(rest.begin(), rest.end(), title_less);
    while (!out.empty() && out.back() == -1) {
        out.pop_back();
    }
    out.insert(out.end(), rest.begin(), rest.end());
    while (!out.empty() && out.back() == -1) {
        out.pop_back();
    }
    if (!has_pinned) {
        // The first place is always a game.
        out.erase(out.begin(), std::find_if(out.begin(), out.end(), [](int i) { return i >= 0; }));
    }
    return out;
}

} // namespace Channel::Order
