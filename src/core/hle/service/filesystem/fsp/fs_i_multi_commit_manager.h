// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <optional>
#include <vector>

#include "core/file_sys/vfs/vfs_types.h"
#include "core/hle/service/service.h"

namespace Service::FileSystem {

class IFileSystem;

class IMultiCommitManager final : public ServiceFramework<IMultiCommitManager> {
public:
    explicit IMultiCommitManager(Core::System& system_);
    ~IMultiCommitManager() override;

    Result Add(std::shared_ptr<IFileSystem> filesystem);
    Result Commit();

private:
    struct PendingFinalization {
        u64 tx_id{};
        FileSys::VirtualDir decision_owner;
        std::vector<FileSys::VirtualDir> remaining_tx;
    };

    std::vector<std::shared_ptr<IFileSystem>> filesystems;
    std::optional<PendingFinalization> pending_finalization;
};

} // namespace Service::FileSystem
