// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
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
    std::vector<std::string> empty_dirs;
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
    u64 bytes_delta_abs = 0;
    bool bytes_delta_negative = false;
};

struct LiveSaveSummary {
    bool exists = false;
    u64 file_count = 0;
    u64 empty_dir_count = 0;
    u64 total_bytes = 0;
    std::string tree_hash;
    std::vector<FileEntry> files;
    std::vector<std::string> empty_dirs;
};

struct RestoreResult {
    bool success = false;
    std::string error;
    std::string warning;
    std::optional<SnapshotMetadata> pre_restore_snapshot;
    std::optional<std::filesystem::path> recovery_dir;
    std::optional<std::filesystem::path> retained_previous_dir;
};

struct WriteEpoch {
    std::shared_mutex live_mutex;
    std::atomic<std::thread::id> writer_thread{};
    std::atomic<u64> generation{0};
    std::atomic<u32> active_writes{0};
    std::atomic<u32> open_writable_files{0};
};

[[nodiscard]] std::shared_ptr<WriteEpoch> GetWriteEpoch(
    const std::filesystem::path& live_save_dir);

class ScopedWriteEpoch final {
public:
    explicit ScopedWriteEpoch(std::shared_ptr<WriteEpoch> epoch)
        : epoch_{std::move(epoch)} {
        if (epoch_) {
            const auto self = std::this_thread::get_id();
            if (epoch_->writer_thread.load(std::memory_order_acquire) == self) {
                reentrant_ = true;
            } else {
                epoch_->live_mutex.lock();
                epoch_->writer_thread.store(self, std::memory_order_release);
            }
            epoch_->active_writes.fetch_add(1, std::memory_order_acq_rel);
            epoch_->generation.fetch_add(1, std::memory_order_release);
        }
    }

    ~ScopedWriteEpoch() {
        if (epoch_) {
            epoch_->generation.fetch_add(1, std::memory_order_release);
            epoch_->active_writes.fetch_sub(1, std::memory_order_acq_rel);
            if (!reentrant_) {
                epoch_->writer_thread.store(std::thread::id{}, std::memory_order_release);
                epoch_->live_mutex.unlock();
            }
        }
    }

    ScopedWriteEpoch(const ScopedWriteEpoch&) = delete;
    ScopedWriteEpoch& operator=(const ScopedWriteEpoch&) = delete;
    ScopedWriteEpoch(ScopedWriteEpoch&&) = delete;
    ScopedWriteEpoch& operator=(ScopedWriteEpoch&&) = delete;

private:
    std::shared_ptr<WriteEpoch> epoch_;
    bool reentrant_ = false;
};

[[nodiscard]] std::filesystem::path DefaultVaultRoot();

[[nodiscard]] u64 ResolveVaultTitleIdFromSaveDir(const std::filesystem::path& live_save_dir,
                                                   u64 fallback_title_id);

[[nodiscard]] std::filesystem::path ScopeDir(const std::filesystem::path& vault_root, u64 title_id,
                                               std::string_view scope_id);

[[nodiscard]] std::optional<SnapshotMetadata> CreateSnapshot(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id,
    const std::filesystem::path& live_save_dir, Trigger trigger, std::string_view label = {},
    const SnapshotOptions& options = {});

void EnqueueAutoSnapshot(const std::filesystem::path& vault_root, u64 title_id,
                         std::string_view scope_id, const std::filesystem::path& live_save_dir,
                         const SnapshotOptions& options = {});

bool WaitForPendingSnapshots(std::optional<std::chrono::milliseconds> timeout = std::nullopt);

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

[[nodiscard]] std::optional<LiveSaveSummary> CaptureLiveSaveSummary(
    const std::filesystem::path& live_save_dir);

[[nodiscard]] DiffSummary DiffSnapshotAgainstLiveSummary(const SnapshotMetadata& snapshot,
                                                         const LiveSaveSummary& live_summary);

[[nodiscard]] std::unordered_map<std::string, DiffSummary> DiffSnapshotsAgainstLive(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id,
    const std::filesystem::path& live_save_dir);

[[nodiscard]] std::optional<DiffSummary> DiffSnapshotAgainstLive(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id,
    std::string_view snapshot_id, const std::filesystem::path& live_save_dir);

[[nodiscard]] RestoreResult RestoreSnapshot(
    const std::filesystem::path& vault_root, u64 title_id, std::string_view scope_id,
    std::string_view snapshot_id, const std::filesystem::path& live_save_dir,
    const SnapshotOptions& options = {});

namespace Detail {
void SetWorkerPausedForTest(bool paused);
void SetLiveReadHookForTest(std::function<void()> hook);
void SetPreVerifyHookForTest(std::function<void()> hook);
void SetPostSwapHookForTest(std::function<void()> hook);
void SetSyncDirectoryHookForTest(std::function<bool(const std::filesystem::path&)> hook);
void SetMaxSnapshotFileBytesForTest(std::optional<u64> max_bytes);
void SetMaxManifestFileBytesForTest(std::optional<u64> max_bytes);
[[nodiscard]] u64 MaxCompressedBlobBytesForTest(u64 max_raw_bytes);
[[nodiscard]] u64 ZstdCompressBoundForTest(u64 max_raw_bytes);
} // namespace Detail

} // namespace Common::SaveVault
