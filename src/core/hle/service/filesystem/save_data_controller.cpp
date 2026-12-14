// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <filesystem>
#include <system_error>
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/transactional_save_directory.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/filesystem/save_data_controller.h"
#include "core/loader/loader.h"

namespace Service::FileSystem {

namespace {

// A default size for normal/journal save data size if application control metadata cannot be found.
// This should be large enough to satisfy even the most extreme requirements (~4.2GB)
constexpr u64 SufficientSaveDataSize = 0xF0000000;

FileSys::SaveDataSize GetDefaultSaveDataSize(Core::System& system, u64 program_id) {
    const FileSys::PatchManager pm{program_id, system.GetFileSystemController(),
                                   system.GetContentProvider()};
    const auto metadata = pm.GetControlMetadata();
    const auto& nacp = metadata.first;

    if (nacp != nullptr) {
        return {nacp->GetDefaultNormalSaveSize(), nacp->GetDefaultJournalSaveSize()};
    }

    return {SufficientSaveDataSize, SufficientSaveDataSize};
}

bool ShouldWrapSaveData(FileSys::SaveDataType type) {
    switch (type) {
    case FileSys::SaveDataType::Account:
    case FileSys::SaveDataType::Device:
        return true;
    default:
        return false;
    }
}

std::filesystem::path GetNoJournalMarkerPath(const FileSys::RealVfsDirectory& real_dir) {
    std::error_code ec;
    const auto raw_dir = std::filesystem::path{Common::FS::ToU8String(real_dir.GetFullPath())};
    auto normalized = std::filesystem::weakly_canonical(raw_dir, ec);
    if (ec || normalized.empty()) {
        normalized = raw_dir.lexically_normal();
    }
    normalized = Common::FS::RemoveTrailingSeparators(normalized);
    const auto leaf = Common::FS::PathToUTF8String(normalized.filename());
    return normalized.parent_path() / ".lichii_save_journal" /
           Common::FS::ToU8String(leaf + ".no_journal");
}

bool IsNoJournalByNacp(Core::System& system, u64 program_id) {
    if (program_id == 0) {
        return false;
    }
    const FileSys::PatchManager pm{program_id, system.GetFileSystemController(),
                                   system.GetContentProvider()};
    const auto metadata = pm.GetControlMetadata();
    const auto& nacp = metadata.first;
    return nacp != nullptr && nacp->GetDefaultNormalSaveSize() > 0 &&
           nacp->GetDefaultJournalSaveSize() == 0;
}

FileSys::VirtualDir WrapSaveDirectoryIfReal(Core::System& system, FileSys::VirtualDir dir,
                                            const FileSys::SaveDataFactory& factory,
                                            FileSys::SaveDataSpaceId space,
                                            const FileSys::SaveDataAttribute& attribute,
                                            bool no_journal) {
    if (dir == nullptr || !ShouldWrapSaveData(attribute.type)) {
        return dir;
    }
    if (!Settings::values.enable_save_journal.GetValue()) {
        return dir;
    }
    if (no_journal) {
        return dir;
    }
    auto* real_dir = dynamic_cast<FileSys::RealVfsDirectory*>(dir.get());
    if (real_dir == nullptr) {
        return dir;
    }
    std::error_code ec;
    if (std::filesystem::exists(GetNoJournalMarkerPath(*real_dir), ec)) {
        return dir;
    }
    const u64 resolved_program_id =
        attribute.program_id != 0 ? attribute.program_id : factory.GetProgramId();
    if (IsNoJournalByNacp(system, resolved_program_id)) {
        return dir;
    }
    const FileSys::SaveTransactionMeta meta{
        .program_id = resolved_program_id,
        .space = space,
        .attribute = attribute,
    };
    return FileSys::TransactionalSaveDirectory::Create(
        std::filesystem::path{Common::FS::ToU8String(real_dir->GetFullPath())},
        &real_dir->GetFilesystem(), meta,
        dir->IsWritable() ? FileSys::OpenMode::ReadWrite : FileSys::OpenMode::Read);
}

} // namespace

SaveDataController::SaveDataController(Core::System& system_,
                                       std::shared_ptr<FileSys::SaveDataFactory> factory_)
    : system{system_}, factory{std::move(factory_)} {}
SaveDataController::~SaveDataController() = default;

Result SaveDataController::CreateSaveData(FileSys::VirtualDir* out_save_data,
                                          FileSys::SaveDataSpaceId space,
                                          const FileSys::SaveDataAttribute& attribute,
                                          bool no_journal) {
    LOG_TRACE(Service_FS, "Creating Save Data for space_id={:01X}, save_struct={}", space,
              attribute.DebugInfo());

    auto save_data = factory->Create(space, attribute);
    if (save_data == nullptr) {
        return FileSys::ResultTargetNotFound;
    }

    if (auto* real_dir = dynamic_cast<FileSys::RealVfsDirectory*>(save_data.get());
        real_dir != nullptr) {
        const auto marker_path = GetNoJournalMarkerPath(*real_dir);
        std::error_code ec;
        if (no_journal) {
            if (Common::FS::CreateDirs(marker_path.parent_path())) {
                Common::FS::IOFile marker{marker_path, Common::FS::FileAccessMode::Write};
                if (marker.IsOpen()) {
                    void(marker.Close());
                }
            }
        } else {
            std::filesystem::remove(marker_path, ec);
            if (std::filesystem::is_empty(marker_path.parent_path(), ec)) {
                std::filesystem::remove(marker_path.parent_path(), ec);
            }
        }
    }

    *out_save_data =
        WrapSaveDirectoryIfReal(system, std::move(save_data), *factory, space, attribute, no_journal);
    return ResultSuccess;
}

Result SaveDataController::OpenSaveData(FileSys::VirtualDir* out_save_data,
                                        FileSys::SaveDataSpaceId space,
                                        const FileSys::SaveDataAttribute& attribute) {
    auto save_data = factory->Open(space, attribute);
    if (save_data == nullptr) {
        return FileSys::ResultTargetNotFound;
    }

    *out_save_data =
        WrapSaveDirectoryIfReal(system, std::move(save_data), *factory, space, attribute, false);
    return ResultSuccess;
}

Result SaveDataController::OpenSaveDataSpace(FileSys::VirtualDir* out_save_data_space,
                                             FileSys::SaveDataSpaceId space) {
    auto save_data_space = factory->GetSaveDataSpaceDirectory(space);
    if (save_data_space == nullptr) {
        return FileSys::ResultTargetNotFound;
    }

    *out_save_data_space = save_data_space;
    return ResultSuccess;
}

FileSys::SaveDataSize SaveDataController::ReadSaveDataSize(FileSys::SaveDataType type, u64 title_id,
                                                           u128 user_id) {
    const auto value = factory->ReadSaveDataSize(type, title_id, user_id);

    if (value.normal == 0 && value.journal == 0) {
        const auto size = GetDefaultSaveDataSize(system, title_id);
        factory->WriteSaveDataSize(type, title_id, user_id, size);
        return size;
    }

    return value;
}

void SaveDataController::WriteSaveDataSize(FileSys::SaveDataType type, u64 title_id, u128 user_id,
                                           FileSys::SaveDataSize new_value) {
    factory->WriteSaveDataSize(type, title_id, user_id, new_value);
}

void SaveDataController::SetAutoCreate(bool state) {
    factory->SetAutoCreate(state);
}

} // namespace Service::FileSystem
