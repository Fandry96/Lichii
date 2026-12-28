// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <filesystem>
#include <system_error>
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/fs_util.h"
#include "common/fs/host_path.h"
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

std::filesystem::path StripExtendedPathPrefix(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto& wide = path.native();
    const auto is_sep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    const auto is_drive = [](wchar_t c) {
        return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
    };
    if (wide.size() >= 6 && is_sep(wide[0]) && is_sep(wide[1]) && wide[2] == L'?' &&
        is_sep(wide[3])) {
        if (wide.size() >= 8 && (wide[4] == L'U' || wide[4] == L'u') &&
            (wide[5] == L'N' || wide[5] == L'n') && (wide[6] == L'C' || wide[6] == L'c') &&
            is_sep(wide[7])) {
            return std::filesystem::path{LR"(\\)" + wide.substr(8)};
        }
        if (is_drive(wide[4]) && wide[5] == L':') {
            return std::filesystem::path{wide.substr(4)};
        }
    }
#endif
    return path;
}

std::filesystem::path GetNoJournalMarkerPath(const FileSys::RealVfsDirectory& real_dir) {
    std::error_code ec;
    const auto raw_dir = StripExtendedPathPrefix(
        std::filesystem::path{Common::FS::ToU8String(real_dir.GetFullPath())});
    auto normalized = std::filesystem::weakly_canonical(Common::FS::NativePath(raw_dir), ec);
    if (ec || normalized.empty()) {
        normalized = raw_dir.lexically_normal();
    } else {
        normalized = StripExtendedPathPrefix(normalized);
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

Result WrapSaveDirectoryIfReal(Core::System& system, FileSys::VirtualDir* out_save_data,
                               FileSys::VirtualDir dir,
                               const FileSys::SaveDataFactory& factory,
                               FileSys::SaveDataSpaceId space,
                               const FileSys::SaveDataAttribute& attribute, bool force_no_journal) {
    if (dir == nullptr || !ShouldWrapSaveData(attribute.type)) {
        *out_save_data = std::move(dir);
        return ResultSuccess;
    }
    auto* real_dir = dir->AsRealDirectory();
    if (real_dir == nullptr) {
        *out_save_data = std::move(dir);
        return ResultSuccess;
    }

    const auto live_dir = std::filesystem::path{Common::FS::ToU8String(real_dir->GetFullPath())};
    std::error_code ec;
    const bool has_no_journal_marker =
        std::filesystem::exists(Common::FS::NativePath(GetNoJournalMarkerPath(*real_dir)), ec);
    if (ec) {
        return ResultUnknown;
    }
    const u64 resolved_program_id =
        attribute.program_id != 0 ? attribute.program_id : factory.GetProgramId();
    const bool can_wrap = Settings::values.enable_save_journal.GetValue() && !force_no_journal &&
                          !has_no_journal_marker &&
                          !IsNoJournalByNacp(system, resolved_program_id);

    if (!can_wrap) {
        // Recover any interrupted journal even when journaling is currently disabled or opted out.
        if (!FileSys::TransactionalSaveDirectory::RecoverPendingJournal(
                live_dir, &real_dir->GetFilesystem())) {
            return ResultUnknown;
        }
        *out_save_data = std::move(dir);
        return ResultSuccess;
    }

    const FileSys::SaveTransactionMeta meta{
        .program_id = resolved_program_id,
        .space = space,
        .attribute = attribute,
    };
    auto wrapped = FileSys::TransactionalSaveDirectory::Create(
        live_dir, &real_dir->GetFilesystem(), meta,
        dir->IsWritable() ? FileSys::OpenMode::ReadWrite : FileSys::OpenMode::Read);
    if (wrapped->HasRecoveryFailed()) {
        return ResultUnknown;
    }
    *out_save_data = std::move(wrapped);
    return ResultSuccess;
}

} // namespace

SaveDataController::SaveDataController(Core::System& system_,
                                       std::shared_ptr<FileSys::SaveDataFactory> factory_)
    : system{system_}, factory{std::move(factory_)} {}
SaveDataController::~SaveDataController() = default;

Result SaveDataController::CreateSaveData(FileSys::VirtualDir* out_save_data,
                                          FileSys::SaveDataSpaceId space,
                                          const FileSys::SaveDataAttribute& attribute,
                                          JournalMode journal_mode) {
    LOG_TRACE(Service_FS, "Creating Save Data for space_id={:01X}, save_struct={}", space,
              attribute.DebugInfo());

    auto save_data = factory->Create(space, attribute);
    if (save_data == nullptr) {
        return FileSys::ResultTargetNotFound;
    }

    if (auto* real_dir = save_data->AsRealDirectory(); real_dir != nullptr) {
        const auto marker_path = GetNoJournalMarkerPath(*real_dir);
        std::error_code ec;
        if (journal_mode == JournalMode::NoJournal) {
            if (!Common::FS::CreateDirs(marker_path.parent_path())) {
                return ResultUnknown;
            }
            Common::FS::IOFile marker{marker_path, Common::FS::FileAccessMode::Write};
            if (!marker.IsOpen() || !marker.Close()) {
                return ResultUnknown;
            }
        } else if (journal_mode == JournalMode::Enabled) {
            const auto native_marker = Common::FS::NativePath(marker_path);
            if (std::filesystem::exists(native_marker, ec)) {
                if (!std::filesystem::remove(native_marker, ec) || ec) {
                    return ResultUnknown;
                }
            } else if (ec) {
                return ResultUnknown;
            }
            const auto native_journal_dir = Common::FS::NativePath(marker_path.parent_path());
            if (std::filesystem::exists(native_journal_dir, ec) && !ec &&
                std::filesystem::is_empty(native_journal_dir, ec) && !ec) {
                std::filesystem::remove(native_journal_dir, ec);
            }
        }
    }

    return WrapSaveDirectoryIfReal(system, out_save_data, std::move(save_data), *factory, space,
                                   attribute, journal_mode == JournalMode::NoJournal);
}

Result SaveDataController::OpenSaveData(FileSys::VirtualDir* out_save_data,
                                        FileSys::SaveDataSpaceId space,
                                        const FileSys::SaveDataAttribute& attribute) {
    auto save_data = factory->Open(space, attribute);
    if (save_data == nullptr) {
        return FileSys::ResultTargetNotFound;
    }

    return WrapSaveDirectoryIfReal(system, out_save_data, std::move(save_data), *factory, space,
                                   attribute, false);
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
