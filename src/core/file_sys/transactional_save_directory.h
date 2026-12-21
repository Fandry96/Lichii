// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/file_sys/fs_save_data_types.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/hle/result.h"

namespace FileSys {

class RealVfsFilesystem;

struct SaveTransactionMeta {
    u64 program_id{};
    SaveDataSpaceId space{};
    SaveDataAttribute attribute{};
};

using PostCommitCallback =
    std::function<void(const std::filesystem::path& committed_dir, const SaveTransactionMeta& meta)>;

void SetSavePostCommitCallback(PostCommitCallback cb);

enum class SaveJournalFaultPoint {
    PublishStageCopy,
    PublishReplace,
    RestoreReplace,
    RemoveCommitMarker,
    SyncDirectory,
    RemoveBackupDir,
};

using SaveJournalFaultHook =
    std::function<bool(SaveJournalFaultPoint point, std::string_view rel_path)>;
using SaveJournalDirSyncErrorHook =
    std::function<std::optional<int>(std::string_view dir_path)>;

void SetSaveJournalFaultHookForTest(SaveJournalFaultHook hook);
void SetSaveJournalDirSyncErrorHookForTest(SaveJournalDirSyncErrorHook hook);

class TransactionalSaveDirectory final : public VfsDirectory {
public:
    struct TransactionState;

    static std::shared_ptr<TransactionalSaveDirectory> Create(
        const std::filesystem::path& live_dir, RealVfsFilesystem* backing_vfs = nullptr,
        SaveTransactionMeta meta = {}, OpenMode open_perms = OpenMode::ReadWrite);
    static bool RecoverPendingJournal(const std::filesystem::path& live_dir,
                                      RealVfsFilesystem* backing_vfs = nullptr);

    TransactionalSaveDirectory(std::shared_ptr<TransactionState> state_, std::string rel_path_,
                               OpenMode perms_);
    ~TransactionalSaveDirectory() override;

    std::shared_ptr<const std::atomic_bool> WatchWritebackErrors() override;

    VirtualFile GetFileRelative(std::string_view relative_path) const override;
    VirtualDir GetDirectoryRelative(std::string_view relative_path) const override;
    VirtualFile GetFile(std::string_view name) const override;
    VirtualDir GetSubdirectory(std::string_view name) const override;
    VirtualFile CreateFileRelative(std::string_view relative_path) override;
    VirtualDir CreateDirectoryRelative(std::string_view relative_path) override;
    bool DeleteSubdirectoryRecursive(std::string_view name) override;
    bool CleanSubdirectoryRecursive(std::string_view name) override;
    std::vector<VirtualFile> GetFiles() const override;
    FileTimeStampRaw GetFileTimeStamp(std::string_view path) const override;
    std::vector<VirtualDir> GetSubdirectories() const override;
    bool IsWritable() const override;
    bool IsReadable() const override;
    std::string GetName() const override;
    VirtualDir GetParentDirectory() const override;
    VirtualDir CreateSubdirectory(std::string_view name) override;
    VirtualFile CreateFile(std::string_view name) override;
    bool DeleteSubdirectory(std::string_view name) override;
    bool DeleteFile(std::string_view name) override;
    Result DeleteFileWithResult(std::string_view name) override;
    bool Rename(std::string_view name) override;
    bool RenameSubdirectory(std::string_view src_path, std::string_view dest_path) override;
    std::string GetFullPath() const override;
    std::map<std::string, VfsEntryType, std::less<>> GetEntries() const override;

    Result CommitDirectory() override;
    Result RollbackDirectory() override;

    // Two-phase commit hooks used by IMultiCommitManager.
    bool SupportsTwoPhaseCommit() const override {
        return true;
    }
    Result PrepareCommit(u64 owner_id = 0, std::string_view decision_path = {}) override;
    Result FinalizeCommit(u64 owner_id = 0) override;
    bool RevertPreparedCommit(u64 owner_id = 0) override;
    std::string GetCommitDecisionPath(u64 owner_id) const override;
    std::string GetCommitMarkerPath() const override;
    Result RecordCommitDecision(u64 owner_id,
                                const std::vector<std::string>& marker_paths) override;
    void ClearCommitDecision(u64 owner_id) override;

    std::filesystem::path GetLivePath() const override;
    bool IsDirty() const;
    bool HasRecoveryFailed() const;

private:
    std::shared_ptr<TransactionState> state;
    std::string rel_path;
    OpenMode perms;
};

} // namespace FileSys
