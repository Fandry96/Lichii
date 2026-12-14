// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <vector>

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
    std::vector<std::shared_ptr<IFileSystem>> filesystems;
};

} // namespace Service::FileSystem
