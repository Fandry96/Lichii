// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Common::SaveVault {

enum class Trigger {
    AutoCommit,
    PreRestore,
    Manual,
};

struct FileEntry {
    std::string rel_path;
    u64 size = 0;
    std::string hash;
};

struct SnapshotMetadata {
    std::string id;
    u64 timestamp_ms = 0;
    Trigger trigger = Trigger::Manual;
    bool pinned = false;
    std::string label;
    u64 total_bytes = 0;
    u64 file_count = 0;
    std::string tree_hash;
    std::vector<FileEntry> files;
};

struct SnapshotOptions {
    u64 min_auto_interval_ms = 30'000;
    std::size_t max_unpinned = 16;
    /// Optional clock override (milliseconds since Unix epoch) for deterministic tests.
    std::optional<u64> now_ms_override;
};

struct DiffSummary {
    u64 added = 0;
    u64 modified = 0;
    u64 removed = 0;
    s64 bytes_delta = 0;
};

struct RestoreResult {
    bool success = false;
    std::string error;
    std::optional<SnapshotMetadata> pre_restore_snapshot;
};

[[nodiscard]] std::filesystem::path DefaultVaultRoot();

[[nodiscard]] std::filesystem::path ScopeDir(const std::filesystem::path& vault_root, u64 title_id,
                                               std::string_view scope_id);

[[nodiscard]] std::optional<SnapshotMetadata> CreateSnapshot(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id,
    const std::filesystem::path& live_save_dir, Trigger trigger, std::string_view label = {},
    const SnapshotOptions& options = {});

void EnqueueAutoSnapshot(const std::filesystem::path& vault_root, u64 title_id,
                         std::string_view scope_id, const std::filesystem::path& live_save_dir,
                         const SnapshotOptions& options = {});

void WaitForPendingSnapshots();

[[nodiscard]] std::vector<SnapshotMetadata> ListSnapshots(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id);

bool PruneSnapshots(const std::filesystem::path& vault_root, u64 title_id,
                    std::string_view scope_id, std::size_t max_unpinned = 16,
                    std::optional<u64> now_ms_override = std::nullopt);

bool SetSnapshotPinnedAndLabel(const std::filesystem::path& vault_root, u64 title_id,
                               std::string_view scope_id, std::string_view snapshot_id,
                               bool pinned, std::string_view label);

bool DeleteSnapshot(const std::filesystem::path& vault_root, u64 title_id,
                    std::string_view scope_id, std::string_view snapshot_id);

[[nodiscard]] std::optional<DiffSummary> DiffSnapshotAgainstLive(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id,
    std::string_view snapshot_id, const std::filesystem::path& live_save_dir);

[[nodiscard]] RestoreResult RestoreSnapshot(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id,
    std::string_view snapshot_id, const std::filesystem::path& live_save_dir,
    const SnapshotOptions& options = {});

namespace Detail {
void SetWorkerPausedForTest(bool paused);
} // namespace Detail

} // namespace Common::SaveVault
