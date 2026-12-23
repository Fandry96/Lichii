// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <functional>
#include <iterator>
#include <list>
#include <optional>
#include <utility>
#include <QHash>
#include <QRegularExpression>
#include <QString>
#include <QStringList>

#include "lichii/mod_store/mod_store_client.h"
#include "lichii/mod_store/mod_store_dialog.h"

namespace ModStore {

enum class Compatibility { Match, Unknown, Mismatch };

inline std::optional<qulonglong> BuildOrdinal(const QString& tag) {
    static const QRegularExpression format(QStringLiteral("\\Abuild-[1-9][0-9]*\\z"));
    bool ok = false;
    const auto number = tag.mid(6).toULongLong(&ok);
    if (!ok || !format.match(tag).hasMatch()) {
        return std::nullopt;
    }
    return number;
}

inline bool KnownBuild(const QString& build) {
    static const QRegularExpression format(QStringLiteral("\\A[0-9A-Fa-f]{64}\\z"));
    return format.match(build).hasMatch() &&
           std::ranges::any_of(build, [](QChar digit) { return digit != QLatin1Char('0'); });
}

inline Compatibility MatchVersion(const QString& selected_title, const GameIdentity& game,
                                  const Version& version, const QString& running_build_tag) {
    if (selected_title != version.title_id ||
        (!game.display_version.isEmpty() && game.display_version != version.game_version) ||
        (KnownBuild(game.build_id) &&
         game.build_id.compare(version.build_id, Qt::CaseInsensitive) != 0)) {
        return Compatibility::Mismatch;
    }
    const auto running = BuildOrdinal(running_build_tag);
    const auto required = BuildOrdinal(version.min_lichii_build);
    if (running && required && *running < *required) {
        return Compatibility::Mismatch;
    }
    return game.installed && !game.display_version.isEmpty() && KnownBuild(game.build_id) &&
                   running && required
               ? Compatibility::Match
               : Compatibility::Unknown;
}

inline Compatibility MatchGitHubBuild(const GameIdentity& game, const GitHubBuild& build) {
    if (!game.installed || !KnownBuild(game.build_id) || build.id.isEmpty()) {
        return Compatibility::Unknown;
    }
    if (build.main) {
        return game.build_id.startsWith(build.id, Qt::CaseInsensitive) ? Compatibility::Match
                                                                      : Compatibility::Mismatch;
    }
    return build.id.size() == 64 && game.build_id.compare(build.id, Qt::CaseInsensitive) == 0
               ? Compatibility::Match
               : Compatibility::Unknown;
}

inline QStringList IdentityPrewarmTargets(
    const QString& selected_title, [[maybe_unused]] const QList<LibraryGame>& library_games) {
    if (selected_title.isEmpty()) {
        return {};
    }
    return {selected_title};
}

inline Compatibility ModCompatibilityForTarget(const Mod& mod, const QString& selected_title,
                                               const GameIdentity& game,
                                               const QString& running_build_tag) {
    if (mod.source == Source::GameBanana || mod.external.has_value()) {
        return Compatibility::Unknown;
    }
    if (!selected_title.isEmpty() && !mod.title_ids.contains(selected_title)) {
        return Compatibility::Mismatch;
    }
    if (mod.github) {
        bool any_checked = false;
        bool any_unknown = false;
        for (const auto& build : mod.github->builds) {
            if (!build.download) {
                continue;
            }
            any_checked = true;
            const auto match = MatchGitHubBuild(game, build);
            if (match == Compatibility::Match) {
                return Compatibility::Match;
            }
            if (match == Compatibility::Unknown) {
                any_unknown = true;
            }
        }
        return (any_checked && !any_unknown) ? Compatibility::Mismatch : Compatibility::Unknown;
    }
    if (mod.versions.isEmpty()) {
        return Compatibility::Unknown;
    }
    bool any_unknown = false;
    for (const auto& version : mod.versions) {
        const auto match = MatchVersion(selected_title, game, version, running_build_tag);
        if (match == Compatibility::Match) {
            return Compatibility::Match;
        }
        if (match == Compatibility::Unknown) {
            any_unknown = true;
        }
    }
    return any_unknown ? Compatibility::Unknown : Compatibility::Mismatch;
}

inline Compatibility ModCompatibility(const Mod& mod, const QString& selected_title,
                                      const std::function<GameIdentity(const QString&)>& lookup,
                                      const QString& running_build_tag) {
    if (!selected_title.isEmpty()) {
        const auto identity =
            mod.title_ids.contains(selected_title) && lookup ? lookup(selected_title)
                                                             : GameIdentity{};
        return ModCompatibilityForTarget(mod, selected_title, identity, running_build_tag);
    }

    bool any_installed = false;
    bool any_checked = false;
    bool any_unknown = false;
    for (const auto& id : mod.title_ids) {
        const auto identity = lookup ? lookup(id) : GameIdentity{};
        if (!identity.installed) {
            continue;
        }
        any_installed = true;
        any_checked = true;
        const auto match = ModCompatibilityForTarget(mod, id, identity, running_build_tag);
        if (match == Compatibility::Match) {
            return Compatibility::Match;
        }
        if (match == Compatibility::Unknown) {
            any_unknown = true;
        }
    }
    if (any_installed) {
        return (!any_checked || any_unknown) ? Compatibility::Unknown : Compatibility::Mismatch;
    }
    for (const auto& id : mod.title_ids) {
        any_checked = true;
        const auto match = ModCompatibilityForTarget(mod, id, GameIdentity{}, running_build_tag);
        if (match == Compatibility::Match) {
            return Compatibility::Match;
        }
        if (match == Compatibility::Unknown) {
            any_unknown = true;
        }
    }
    return (!any_checked || any_unknown) ? Compatibility::Unknown : Compatibility::Mismatch;
}

inline QStringList ModTargetGameVersions(const Mod& mod, const QString& selected_title) {
    QStringList versions;
    for (const auto& version : mod.versions) {
        if ((!selected_title.isEmpty() && version.title_id != selected_title) ||
            version.game_version.isEmpty() || versions.contains(version.game_version)) {
            continue;
        }
        versions.append(version.game_version);
    }
    return versions;
}

inline constexpr qsizetype MaxCachedModDetails = 256;

class DetailCache final {
public:
    explicit DetailCache(qsizetype capacity = MaxCachedModDetails)
        : max_entries(std::max<qsizetype>(1, capacity)) {}

    DetailCache(const DetailCache&) = delete;
    DetailCache& operator=(const DetailCache&) = delete;

    void clear() {
        entries.clear();
        lru_order.clear();
    }

    [[nodiscard]] qsizetype size() const noexcept {
        return entries.size();
    }

    [[nodiscard]] bool contains(const QString& id) const {
        return entries.contains(id);
    }

    [[nodiscard]] const Mod* find(const QString& id) {
        const auto it = entries.find(id);
        if (it == entries.end()) {
            return nullptr;
        }
        lru_order.splice(lru_order.end(), lru_order, it->order_it);
        return &it->mod;
    }

    void insert(const QString& id, Mod mod) {
        if (id.isEmpty()) {
            return;
        }
        if (const auto it = entries.find(id); it != entries.end()) {
            it->mod = std::move(mod);
            lru_order.splice(lru_order.end(), lru_order, it->order_it);
            return;
        }
        while (entries.size() >= max_entries && !lru_order.empty()) {
            entries.remove(lru_order.front());
            lru_order.pop_front();
        }
        lru_order.push_back(id);
        entries.insert(id, Entry{.mod = std::move(mod), .order_it = std::prev(lru_order.end())});
    }

private:
    struct Entry {
        Mod mod;
        std::list<QString>::iterator order_it;
    };

    qsizetype max_entries;
    QHash<QString, Entry> entries;
    std::list<QString> lru_order;
};

} // namespace ModStore
