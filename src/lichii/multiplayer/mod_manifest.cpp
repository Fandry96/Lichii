// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>
#include <QStringList>

#include "common/fs/path_util.h"
#include "common/room_mod_manifest.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/registered_cache.h"
#include "lichii/multiplayer/mod_manifest.h"

namespace MultiplayerModManifest {

std::vector<std::string> CollectLocalGameMods(const Core::System* system, u64 game_id,
                                              bool* out_truncated, bool enforce_cap) {
    if (out_truncated != nullptr) {
        *out_truncated = false;
    }
    if (game_id == 0) {
        return {};
    }

    std::optional<u64> parent_id;
    if (system != nullptr) {
        parent_id = system->GetContentProvider().GetParentApplicationId(game_id);
    }

    std::vector<std::string> disabled;
    if (const auto disabled_it = Settings::values.disabled_addons.find(game_id);
        disabled_it != Settings::values.disabled_addons.end()) {
        disabled.insert(disabled.end(), disabled_it->second.begin(), disabled_it->second.end());
    }
    if (parent_id.has_value() && *parent_id != game_id) {
        if (const auto parent_it = Settings::values.disabled_addons.find(*parent_id);
            parent_it != Settings::values.disabled_addons.end()) {
            disabled.insert(disabled.end(), parent_it->second.begin(), parent_it->second.end());
        }
    }

    const auto sdmc_load_dir =
        Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir) / "atmosphere" / "contents";
    return Common::RoomModManifest::CollectActiveGameMods(
        Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir), game_id, disabled,
        Settings::values.online_service_redirect.GetValue(), parent_id, out_truncated,
        sdmc_load_dir, enforce_cap);
}

QString JoinModNames(const std::vector<std::string>& items) {
    QStringList list;
    list.reserve(static_cast<qsizetype>(items.size()));
    for (const auto& item : items) {
        list.append(QString::fromStdString(item));
    }
    return list.join(QStringLiteral(", "));
}

} // namespace MultiplayerModManifest
