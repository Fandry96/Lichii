// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>

#include "common/save_vault.h"
#include "core/file_sys/fsa/fs_i_file.h"
#include "core/hle/service/cmif_types.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/service.h"

namespace Service::FileSystem {

class IFile final : public ServiceFramework<IFile> {
public:
    explicit IFile(Core::System& system_, FileSys::VirtualFile file_,
                   std::shared_ptr<Common::SaveVault::WriteEpoch> write_epoch_ = {},
                   bool is_writable_ = true);
    ~IFile() override;

    Result Read(FileSys::ReadOption option, Out<s64> out_size, s64 offset,
                const OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure>
                    out_buffer,
                s64 size);
    Result Write(
        const InBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> buffer,
        FileSys::WriteOption option, s64 offset, s64 size);
    Result Flush();
    Result SetSize(s64 size);
    Result GetSize(Out<s64> out_size);

    [[nodiscard]] bool ShouldSerializeReadWithEpoch() const noexcept;

private:
    void MarkWritableRegistered() noexcept;

    std::unique_ptr<FileSys::Fsa::IFile> backend;
    std::shared_ptr<Common::SaveVault::WriteEpoch> write_epoch;
    std::atomic<bool> writable_registered{false};
};

} // namespace Service::FileSystem
