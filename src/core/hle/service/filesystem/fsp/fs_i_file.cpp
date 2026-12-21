// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>
#include <utility>

#include "common/nx2_activity.h"
#include "core/file_sys/errors.h"
#include "core/hle/service/cmif_serialization.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/hle/service/filesystem/fsp/fs_read_trace.h"

namespace Service::FileSystem {

IFile::IFile(Core::System& system_, FileSys::VirtualFile file_,
             std::shared_ptr<Common::SaveVault::WriteEpoch> write_epoch_, bool is_writable_)
    : ServiceFramework{system_, "IFile"}, backend{std::make_unique<FileSys::Fsa::IFile>(file_)},
      write_epoch{std::move(write_epoch_)} {
    if (write_epoch && is_writable_) {
        MarkWritableRegistered();
    }
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, D<&IFile::Read>, "Read"},
        {1, D<&IFile::Write>, "Write"},
        {2, D<&IFile::Flush>, "Flush"},
        {3, D<&IFile::SetSize>, "SetSize"},
        {4, D<&IFile::GetSize>, "GetSize"},
        {5, nullptr, "OperateRange"},
        {6, nullptr, "OperateRangeWithBuffer"},
    };
    // clang-format on
    RegisterHandlers(functions);
}

IFile::~IFile() {
    if (!write_epoch) {
        return;
    }
    const bool was_writable = writable_registered.load(std::memory_order_acquire);
    if (was_writable || write_epoch->open_writable_files.load(std::memory_order_acquire) != 0) {
        const Common::SaveVault::ScopedWriteEpoch epoch_guard{write_epoch};
        if (backend) {
            (void)backend->Flush();
            backend.reset();
        }
        if (was_writable) {
            write_epoch->open_writable_files.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
}

bool IFile::ShouldSerializeReadWithEpoch() const noexcept {
    if (!write_epoch) {
        return false;
    }
    return writable_registered.load(std::memory_order_acquire) ||
           write_epoch->open_writable_files.load(std::memory_order_acquire) != 0;
}

void IFile::MarkWritableRegistered() noexcept {
    if (write_epoch && !writable_registered.exchange(true, std::memory_order_acq_rel)) {
        write_epoch->open_writable_files.fetch_add(1, std::memory_order_acq_rel);
    }
}

Result IFile::Read(
    FileSys::ReadOption option, Out<s64> out_size, s64 offset,
    const OutBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> out_buffer,
    s64 size) {
    LOG_DEBUG(Service_FS, "called, option={}, offset={:#x}, length={}", option.value, offset,
              size);

    R_UNLESS(size >= 0 && static_cast<u64>(size) <= out_buffer.size(), FileSys::ResultInvalidSize);

    // Read the data from the Storage backend. Writable FILE* handles (including shared cached
    // RealVfsFile instances while any writable IFile is open) may implicitly flush dirty stdio
    // write buffers during seek/read, so serialize with live snapshot capture.
    const ReadTraceScope trace{ReadTraceSource::File, size};
    std::optional<Common::SaveVault::ScopedWriteEpoch> epoch_guard;
    if (ShouldSerializeReadWithEpoch()) {
        epoch_guard.emplace(write_epoch);
    }
    const Result result =
        backend->Read(reinterpret_cast<size_t*>(out_size.Get()), offset, out_buffer.data(), size);
    epoch_guard.reset();
    if (result.IsSuccess()) {
        Common::Nx2Activity::NoteGuestRead(static_cast<u64>(*out_size));
    }
    R_RETURN(result);
}

Result IFile::Write(
    const InBuffer<BufferAttr_HipcMapAlias | BufferAttr_HipcMapTransferAllowsNonSecure> buffer,
    FileSys::WriteOption option, s64 offset, s64 size) {
    LOG_DEBUG(Service_FS, "called, option={}, offset={:#x}, length={}", option.value, offset,
              size);

    R_UNLESS(size >= 0 && static_cast<u64>(size) <= buffer.size(), FileSys::ResultInvalidSize);

    const Common::SaveVault::ScopedWriteEpoch epoch_guard{write_epoch};
    MarkWritableRegistered();
    R_RETURN(backend->Write(offset, buffer.data(), size, option));
}

Result IFile::Flush() {
    LOG_DEBUG(Service_FS, "called");

    const Common::SaveVault::ScopedWriteEpoch epoch_guard{write_epoch};
    R_RETURN(backend->Flush());
}

Result IFile::SetSize(s64 size) {
    LOG_DEBUG(Service_FS, "called, size={}", size);

    const Common::SaveVault::ScopedWriteEpoch epoch_guard{write_epoch};
    MarkWritableRegistered();
    R_RETURN(backend->SetSize(size));
}

Result IFile::GetSize(Out<s64> out_size) {
    LOG_DEBUG(Service_FS, "called");

    std::optional<Common::SaveVault::ScopedWriteEpoch> epoch_guard;
    if (ShouldSerializeReadWithEpoch()) {
        epoch_guard.emplace(write_epoch);
    }
    R_RETURN(backend->GetSize(out_size));
}

} // namespace Service::FileSystem
