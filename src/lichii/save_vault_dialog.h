// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <QString>

#include "common/common_types.h"
#include "common/save_vault.h"
#include "core/file_sys/vfs/vfs_types.h"
#include "lichii/spotlight/dialog.h"

class QCheckBox;
class QComboBox;
class QLabel;
class QVBoxLayout;

namespace Core {
class System;
}

namespace Spotlight {
class Notice;
class PillButton;
} // namespace Spotlight

class SaveVaultDialog final : public Spotlight::Dialog {
    Q_OBJECT

public:
    explicit SaveVaultDialog(Core::System& system, u64 title_id, const QString& game_title,
                             const FileSys::VirtualFile& game_file, QWidget* parent = nullptr);
    ~SaveVaultDialog() override;

private:
    struct ScopeInfo {
        u64 vault_title_id = 0;
        std::string scope_id;
        QString display_name;
        std::filesystem::path live_save_dir;
    };

    void ResolveScopes(const FileSys::VirtualFile& game_file);
    void RefreshSnapshots(bool reuse_cached_live = false);
    void ShowNotice(const QString& text, bool is_error, bool is_warning = false);
    void CreateManualSnapshot();
    void TogglePinSnapshot(const std::string& snapshot_id, bool currently_pinned,
                           const std::string& current_label);
    void EditSnapshotLabel(const std::string& snapshot_id, bool currently_pinned,
                           const std::string& current_label);
    void RestoreSnapshotById(const std::string& snapshot_id, const QString& display_name);
    void DeleteSnapshotById(const std::string& snapshot_id, const QString& display_name);
    const ScopeInfo* CurrentScope() const;

    Core::System& system;
    u64 title_id;
    std::filesystem::path vault_root;
    std::vector<ScopeInfo> scopes;
    int current_scope_index = 0;
    std::optional<Common::SaveVault::LiveSaveSummary> cached_live_summary;
    int cached_live_scope_index = -1;

    QComboBox* scope_combo = nullptr;
    QLabel* scope_label = nullptr;
    QLabel* live_summary = nullptr;
    QCheckBox* auto_snapshot_check = nullptr;
    Spotlight::PillButton* snapshot_button = nullptr;
    Spotlight::Notice* notice = nullptr;
    QVBoxLayout* rows_layout = nullptr;
    QWidget* rows_container = nullptr;
};
