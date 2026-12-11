// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/scope_exit.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/transactional_save_directory.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"

namespace Service::FileSystem {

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

    std::vector<std::shared_ptr<FileSys::TransactionalSaveDirectory>> prepared_tx;
    prepared_tx.reserve(filesystems.size());

    const auto revert_all = [&prepared_tx] {
        for (auto it = prepared_tx.rbegin(); it != prepared_tx.rend(); ++it) {
            (*it)->RevertPreparedCommit();
        }
    };

    for (const auto& fs : filesystems) {
        auto tx = std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(
            fs->GetFsaFileSystem().GetBackingDirectory());
        if (tx != nullptr) {
            const Result res = tx->PrepareCommit();
            if (res != ResultSuccess) {
                revert_all();
                R_RETURN(res);
            }
            prepared_tx.push_back(std::move(tx));
        } else {
            const Result res = fs->Commit();
            if (res != ResultSuccess) {
                revert_all();
                R_RETURN(res);
            }
        }
    }

    for (const auto& tx : prepared_tx) {
        tx->FinalizeCommit();
    }

    R_SUCCEED();
}

} // namespace Service::FileSystem
