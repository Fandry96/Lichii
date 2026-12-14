// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>

#include "common/scope_exit.h"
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
    filesystems.push_back(std::move(filesystem));
    R_SUCCEED();
}

Result IMultiCommitManager::Commit() {
    SCOPE_EXIT {
        filesystems.clear();
    };

    for (const auto& fs : filesystems) {
        if (fs->GetFsaFileSystem().HasWritebackError()) {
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
    prepared_tx.reserve(filesystems.size());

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
                if (!revert_all()) {
                    R_THROW(ResultUnknown);
                }
                R_RETURN(res);
            }
            prepared_tx.push_back(std::move(dir));
        } else {
            const Result res = fs->Commit();
            if (res != ResultSuccess) {
                if (!revert_all()) {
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
            if (!revert_all()) {
                R_THROW(ResultUnknown);
            }
            R_RETURN(dec_res);
        }
    }

    bool all_finalized = true;
    for (const auto& tx : prepared_tx) {
        if (tx->FinalizeCommit(tx_id) != ResultSuccess) {
            all_finalized = false;
        }
    }
    if (!all_finalized) {
        R_THROW(ResultUnknown);
    }

    if (!prepared_tx.empty() && !decision_path.empty()) {
        prepared_tx.front()->ClearCommitDecision(tx_id);
    }

    R_SUCCEED();
}

} // namespace Service::FileSystem
