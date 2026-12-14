// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>

#include "core/file_sys/errors.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"

namespace Service::FileSystem {

namespace {

u64 GenerateMultiCommitId() {
    static std::atomic<u64> counter{1};
    const u64 seq = counter.fetch_add(1, std::memory_order_relaxed);
    const u64 now =
        static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count());
    const u64 id = (now << 16) ^ seq;
    return id != 0 ? id : 1;
}

} // namespace

IMultiCommitManager::IMultiCommitManager(Core::System& system_)
    : ServiceFramework{system_, "IMultiCommitManager"} {
    static const FunctionInfo functions[] = {
        {1, D<&IMultiCommitManager::Add>, "Add"},
        {2, D<&IMultiCommitManager::Commit>, "Commit"},
    };
    RegisterHandlers(functions);
}

IMultiCommitManager::~IMultiCommitManager() = default;

Result IMultiCommitManager::Add(std::shared_ptr<IFileSystem> filesystem) {
    R_UNLESS(filesystem != nullptr, FileSys::ResultNullptrArgument);
    for (const auto& existing : filesystems) {
        if (existing == filesystem) {
            R_THROW(FileSys::ResultInvalidArgument);
        }
    }
    R_UNLESS(!pending_finalization.has_value(), FileSys::ResultTargetLocked);
    filesystems.push_back(std::move(filesystem));
    R_SUCCEED();
}

Result IMultiCommitManager::Commit() {
    if (pending_finalization.has_value()) {
        std::vector<FileSys::VirtualDir> still_remaining;
        std::vector<std::shared_ptr<IFileSystem>> remaining_fs;
        for (std::size_t i = 0; i < pending_finalization->remaining_tx.size(); ++i) {
            const auto& tx = pending_finalization->remaining_tx[i];
            if (tx->FinalizeCommit(pending_finalization->tx_id) != ResultSuccess) {
                still_remaining.push_back(tx);
                if (i < filesystems.size()) {
                    remaining_fs.push_back(filesystems[i]);
                }
            }
        }
        if (!still_remaining.empty()) {
            pending_finalization->remaining_tx = std::move(still_remaining);
            filesystems = std::move(remaining_fs);
            R_THROW(ResultUnknown);
        }
        if (pending_finalization->decision_owner) {
            pending_finalization->decision_owner->ClearCommitDecision(pending_finalization->tx_id);
        }
        pending_finalization.reset();
        filesystems.clear();
        R_SUCCEED();
    }

    for (const auto& fs : filesystems) {
        if (fs->GetFsaFileSystem().HasWritebackError()) {
            filesystems.clear();
            R_THROW(ResultUnknown);
        }
    }

    const u64 tx_id = GenerateMultiCommitId();
    FileSys::VirtualDir first_tx;
    for (const auto& fs : filesystems) {
        const auto& dir = fs->GetFsaFileSystem().GetBackingDirectory();
        if (dir && dir->SupportsTwoPhaseCommit()) {
            first_tx = dir;
            break;
        }
    }
    const std::string decision_path =
        first_tx ? first_tx->GetCommitDecisionPath(tx_id) : std::string{};

    std::vector<FileSys::VirtualDir> prepared_tx;
    std::vector<std::shared_ptr<IFileSystem>> prepared_fs;
    prepared_tx.reserve(filesystems.size());
    prepared_fs.reserve(filesystems.size());

    const auto revert_all = [&prepared_tx, tx_id]() -> bool {
        bool all_reverted = true;
        for (auto it = prepared_tx.rbegin(); it != prepared_tx.rend(); ++it) {
            if (!(*it)->RevertPreparedCommit(tx_id)) {
                all_reverted = false;
            }
        }
        return all_reverted;
    };

    for (const auto& fs : filesystems) {
        auto dir = fs->GetFsaFileSystem().GetBackingDirectory();
        if (dir && dir->SupportsTwoPhaseCommit()) {
            const Result res = dir->PrepareCommit(tx_id, decision_path);
            if (res != ResultSuccess) {
                const bool reverted = revert_all();
                filesystems.clear();
                if (!reverted) {
                    R_THROW(ResultUnknown);
                }
                R_RETURN(res);
            }
            prepared_tx.push_back(std::move(dir));
            prepared_fs.push_back(fs);
        } else {
            const Result res = fs->Commit();
            if (res != ResultSuccess) {
                const bool reverted = revert_all();
                filesystems.clear();
                if (!reverted) {
                    R_THROW(ResultUnknown);
                }
                R_RETURN(res);
            }
        }
    }

    if (!prepared_tx.empty() && !decision_path.empty()) {
        std::vector<std::string> marker_paths;
        marker_paths.reserve(prepared_tx.size());
        for (const auto& tx : prepared_tx) {
            marker_paths.push_back(tx->GetCommitMarkerPath());
        }
        const Result dec_res = prepared_tx.front()->RecordCommitDecision(tx_id, marker_paths);
        if (dec_res != ResultSuccess) {
            const bool reverted = revert_all();
            filesystems.clear();
            if (!reverted) {
                R_THROW(ResultUnknown);
            }
            R_RETURN(dec_res);
        }
    }

    std::vector<FileSys::VirtualDir> still_remaining;
    std::vector<std::shared_ptr<IFileSystem>> remaining_fs;
    for (std::size_t i = 0; i < prepared_tx.size(); ++i) {
        if (prepared_tx[i]->FinalizeCommit(tx_id) != ResultSuccess) {
            still_remaining.push_back(prepared_tx[i]);
            remaining_fs.push_back(prepared_fs[i]);
        }
    }
    if (!still_remaining.empty()) {
        pending_finalization = PendingFinalization{
            .tx_id = tx_id,
            .decision_owner = prepared_tx.front(),
            .remaining_tx = std::move(still_remaining),
        };
        filesystems = std::move(remaining_fs);
        R_THROW(ResultUnknown);
    }

    if (!prepared_tx.empty() && !decision_path.empty()) {
        prepared_tx.front()->ClearCommitDecision(tx_id);
    }

    filesystems.clear();
    R_SUCCEED();
}

} // namespace Service::FileSystem
