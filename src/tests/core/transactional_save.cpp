// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/save_vault.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fsa/fs_i_filesystem.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/transactional_save_directory.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"
#include "core/hle/service/filesystem/fsp/fsp_types.h"
#include "core/hle/service/filesystem/save_data_controller.h"
#include "frontend_common/data_manager.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/temp_dir.h"
#include "tests/core/system_test_context.h"

namespace {

namespace FS = Common::FS;

void WriteHostFile(const std::filesystem::path& path, std::string_view content) {
    REQUIRE(FS::CreateParentDirs(path));
    FS::IOFile file{path, FS::FileAccessMode::Write};
    REQUIRE(file.IsOpen());
    REQUIRE(file.WriteString(content) == content.size());
    REQUIRE(file.Close());
}

std::string ReadHostFile(const std::filesystem::path& path) {
    FS::IOFile file{path, FS::FileAccessMode::Read};
    REQUIRE(file.IsOpen());
    std::string out(file.GetSize(), '\0');
    if (!out.empty()) {
        REQUIRE(file.ReadSpan(std::span<char>{out}) == out.size());
    }
    return out;
}

std::string ReadVfsFile(const FileSys::VirtualFile& file) {
    REQUIRE(file != nullptr);
    const auto bytes = file->ReadAllBytes();
    return std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

void WriteVfsFile(const FileSys::VirtualFile& file, std::string_view content) {
    REQUIRE(file != nullptr);
    REQUIRE(file->Resize(content.size()));
    if (!content.empty()) {
        REQUIRE(file->Write(reinterpret_cast<const u8*>(content.data()), content.size(), 0) ==
                content.size());
    }
}

class FailingCommitDirectory final : public FileSys::ReadOnlyVfsDirectory {
public:
    std::vector<FileSys::VirtualFile> GetFiles() const override {
        return {};
    }
    std::vector<FileSys::VirtualDir> GetSubdirectories() const override {
        return {};
    }
    std::string GetName() const override {
        return "failing";
    }
    FileSys::VirtualDir GetParentDirectory() const override {
        return nullptr;
    }
    Result CommitDirectory() override {
        return ResultUnknown;
    }
};

} // Anonymous namespace

TEST_CASE("TransactionalSaveDirectory discards uncommitted writes on simulated crash",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-crash"};
    const auto live_dir = temp / "0100000000010000";
    const auto journal_dir = temp / ".lichii_save_journal";
    WriteHostFile(live_dir / "slot1.sav", "committed-v1");

    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        REQUIRE(ReadVfsFile(tx->GetFile("slot1.sav")) == "committed-v1");
        // Live directory untouched before writes.
        CHECK_FALSE(std::filesystem::exists(journal_dir / "0100000000010000.work"));

        auto file = tx->GetFile("slot1.sav");
        WriteVfsFile(file, "uncommitted-corrupt");
        auto added = tx->CreateFile("extra.sav");
        WriteVfsFile(added, "orphan");
        CHECK(tx->IsDirty());
        CHECK(std::filesystem::exists(journal_dir / "0100000000010000.work"));
        // Host live_dir must still hold v1!
        CHECK(ReadHostFile(live_dir / "slot1.sav") == "committed-v1");
        CHECK_FALSE(std::filesystem::exists(live_dir / "extra.sav"));
    }

    // Reopen after simulated crash: stale .work is discarded and live_dir stays at v1.
    auto reopened = FileSys::TransactionalSaveDirectory::Create(live_dir);
    CHECK_FALSE(std::filesystem::exists(journal_dir / "0100000000010000.work"));
    CHECK(ReadVfsFile(reopened->GetFile("slot1.sav")) == "committed-v1");
    CHECK(reopened->GetFile("extra.sav") == nullptr);
}

TEST_CASE("TransactionalSaveDirectory commits atomically with open VfsFile handles",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-commit"};
    const auto live_dir = temp / "0100000000020000";
    const auto journal_dir = temp / ".lichii_save_journal";
    WriteHostFile(live_dir / "main.bin", "v1-data");

    FileSys::RealVfsFilesystem backing_vfs;
    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir, &backing_vfs);

    // Keep an open backing_vfs handle and open transactional handles across Commit().
    auto external_reader = backing_vfs.OpenFile(FS::PathToUTF8String(live_dir / "main.bin"));
    REQUIRE(external_reader != nullptr);
    CHECK(ReadVfsFile(external_reader) == "v1-data");

    auto open_tx_file = tx->GetFile("main.bin");
    REQUIRE(open_tx_file != nullptr);
    WriteVfsFile(open_tx_file, "v2-committed");

    auto sub_file = tx->CreateFileRelative("nested/sub.bin");
    WriteVfsFile(sub_file, "nested-v2");

    bool callback_fired = false;
    FileSys::SetSavePostCommitCallback(
        [&](const std::filesystem::path& committed_dir, const FileSys::SaveTransactionMeta&) {
            callback_fired = true;
            // PostCommitCallback sees the newly committed state on disk after atomic publish.
            CHECK(ReadHostFile(committed_dir / "main.bin") == "v2-committed");
            CHECK(ReadHostFile(committed_dir / "nested" / "sub.bin") == "nested-v2");
        });
    SCOPE_EXIT {
        FileSys::SetSavePostCommitCallback(nullptr);
    };

    FileSys::Fsa::IFileSystem fsa{tx, true};
    REQUIRE(fsa.Commit() == ResultSuccess);
    CHECK(callback_fired);
    CHECK_FALSE(tx->IsDirty());
    CHECK_FALSE(std::filesystem::exists(journal_dir / "0100000000020000.work"));
    CHECK_FALSE(std::filesystem::exists(journal_dir / "0100000000020000.prev"));
    CHECK_FALSE(std::filesystem::exists(journal_dir / "0100000000020000.committing"));

    CHECK(ReadHostFile(live_dir / "main.bin") == "v2-committed");
    CHECK(ReadHostFile(live_dir / "nested" / "sub.bin") == "nested-v2");
    CHECK(ReadVfsFile(open_tx_file) == "v2-committed");
}

TEST_CASE("TransactionalSaveDirectory recovers interrupted mid-swap commit", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-recover"};
    const auto live_dir = temp / "0100000000030000";
    const auto journal_dir = temp / ".lichii_save_journal";
    const auto prev_dir = journal_dir / "0100000000030000.prev";
    const auto work_dir = journal_dir / "0100000000030000.work";
    const auto committing = journal_dir / "0100000000030000.committing";

    WriteHostFile(prev_dir / "save.dat", "last-good");
    WriteHostFile(work_dir / "save.dat", "partial-swap");
    WriteHostFile(committing, "");
    REQUIRE_FALSE(std::filesystem::exists(live_dir));

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
    CHECK(std::filesystem::exists(live_dir));
    CHECK(ReadHostFile(live_dir / "save.dat") == "last-good");
    CHECK(ReadVfsFile(tx->GetFile("save.dat")) == "last-good");
    CHECK_FALSE(std::filesystem::exists(committing));
    CHECK_FALSE(std::filesystem::exists(prev_dir));
    CHECK_FALSE(std::filesystem::exists(work_dir));
}

TEST_CASE("TransactionalSaveDirectory Rollback discards staged edits and deletes",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-rollback"};
    const auto live_dir = temp / "0100000000040000";
    WriteHostFile(live_dir / "keep.dat", "original");
    WriteHostFile(live_dir / "sub" / "item.dat", "sub-original");

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
    FileSys::Fsa::IFileSystem fsa{tx, true};

    REQUIRE(tx->DeleteFile("keep.dat"));
    REQUIRE(tx->DeleteSubdirectoryRecursive("sub"));
    auto added = tx->CreateFile("temp.dat");
    WriteVfsFile(added, "transient");
    REQUIRE(tx->IsDirty());

    REQUIRE(fsa.Rollback() == ResultSuccess);
    CHECK_FALSE(tx->IsDirty());
    CHECK(ReadVfsFile(tx->GetFile("keep.dat")) == "original");
    CHECK(ReadVfsFile(tx->GetFileRelative("sub/item.dat")) == "sub-original");
    CHECK(tx->GetFile("temp.dat") == nullptr);
}

TEST_CASE("TransactionalSaveDirectory multi-handle coherence and IMultiCommitManager rollback",
          "[core][vfs]") {
    ScopedSystemTestContext ctx;
    Core::System system{Service::Account::ProfileStorage::Scratch};

    const auto save1_dir = ctx.Directory() / "save1";
    const auto save2_dir = ctx.Directory() / "save2";
    WriteHostFile(save1_dir / "a.bin", "a-v1");
    WriteHostFile(save2_dir / "b.bin", "b-v1");

    auto tx1_a = FileSys::TransactionalSaveDirectory::Create(save1_dir);
    auto tx1_b = FileSys::TransactionalSaveDirectory::Create(save1_dir);
    auto tx2 = FileSys::TransactionalSaveDirectory::Create(save2_dir);

    // Multi-handle coherence: write via tx1_a is immediately visible via tx1_b before Commit().
    WriteVfsFile(tx1_a->GetFile("a.bin"), "a-v2");
    CHECK(ReadVfsFile(tx1_b->GetFile("a.bin")) == "a-v2");
    WriteVfsFile(tx2->GetFile("b.bin"), "b-v2");

    const Service::FileSystem::SizeGetter zero_sizes{[] { return 0ULL; }, [] { return 0ULL; }};
    auto fs1 = std::make_shared<Service::FileSystem::IFileSystem>(system, tx1_a, zero_sizes, true);
    auto fs2 = std::make_shared<Service::FileSystem::IFileSystem>(system, tx2, zero_sizes, true);
    auto failing_fs = std::make_shared<Service::FileSystem::IFileSystem>(
        system, std::make_shared<FailingCommitDirectory>(), zero_sizes, true);

    Service::FileSystem::IMultiCommitManager manager{system};
    CHECK(manager.Add(nullptr) == FileSys::ResultNullptrArgument);
    REQUIRE(manager.Add(fs1) == ResultSuccess);
    CHECK(manager.Add(fs1) == FileSys::ResultInvalidArgument);
    REQUIRE(manager.Add(fs2) == ResultSuccess);
    REQUIRE(manager.Add(failing_fs) == ResultSuccess);

    // Failing third filesystem must roll back fs1 and fs2 live directories to v1.
    CHECK(manager.Commit() != ResultSuccess);
    CHECK(ReadHostFile(save1_dir / "a.bin") == "a-v1");
    CHECK(ReadHostFile(save2_dir / "b.bin") == "b-v1");

    // Re-adding fs1 and fs2 without the failing filesystem commits both atomically.
    REQUIRE(manager.Add(fs1) == ResultSuccess);
    REQUIRE(manager.Add(fs2) == ResultSuccess);
    REQUIRE(manager.Commit() == ResultSuccess);
    CHECK(ReadHostFile(save1_dir / "a.bin") == "a-v2");
    CHECK(ReadHostFile(save2_dir / "b.bin") == "b-v2");
}

TEST_CASE("SaveDataController opt-in setting and Account/Device/NoJournal/System wrapping",
          "[core][vfs]") {
    ScopedSystemTestContext ctx;
    Core::System system{Service::Account::ProfileStorage::Scratch};
    FileSys::RealVfsFilesystem real;
    const auto save_root = real.OpenDirectory(FS::PathToUTF8String(ctx.Directory() / "saves"),
                                              FileSys::OpenMode::ReadWrite);
    auto factory = std::make_shared<FileSys::SaveDataFactory>(system, 0x0100000000010000ULL,
                                                              save_root);
    Service::FileSystem::SaveDataController controller{system, factory};

    const bool prev_enable = Settings::values.enable_save_journal.GetValue();
    SCOPE_EXIT {
        Settings::values.enable_save_journal.SetValue(prev_enable);
    };

    // 1. Opt-in default (false) skips wrapping cleanly.
    Settings::values.enable_save_journal.SetValue(false);
    FileSys::SaveDataAttribute attr{};
    attr.program_id = 0x0100000000010000ULL;
    attr.type = FileSys::SaveDataType::Account;
    FileSys::VirtualDir disabled_dir{};
    REQUIRE(controller.CreateSaveData(&disabled_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(disabled_dir) == nullptr);

    // 2. When enabled, wrap ONLY Account and Device (not System/Cache/Temp or NoJournal).
    Settings::values.enable_save_journal.SetValue(true);

    FileSys::VirtualDir account_dir{};
    REQUIRE(controller.CreateSaveData(&account_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(account_dir) != nullptr);

    attr.type = FileSys::SaveDataType::Device;
    FileSys::VirtualDir device_dir{};
    REQUIRE(controller.CreateSaveData(&device_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(device_dir) != nullptr);

    // NoJournal Account save is not wrapped on create or reopen.
    FileSys::SaveDataAttribute no_journal_attr{};
    no_journal_attr.program_id = 0x0100000000099999ULL;
    no_journal_attr.type = FileSys::SaveDataType::Account;
    FileSys::VirtualDir no_journal_create{};
    REQUIRE(controller.CreateSaveData(&no_journal_create, FileSys::SaveDataSpaceId::User,
                                      no_journal_attr, true) == ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(no_journal_create) ==
          nullptr);
    FileSys::VirtualDir no_journal_open{};
    REQUIRE(controller.OpenSaveData(&no_journal_open, FileSys::SaveDataSpaceId::User,
                                    no_journal_attr) == ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(no_journal_open) ==
          nullptr);

    attr.type = FileSys::SaveDataType::System;
    attr.system_save_data_id = 0x8000000000000010ULL;
    FileSys::VirtualDir system_dir{};
    REQUIRE(controller.CreateSaveData(&system_dir, FileSys::SaveDataSpaceId::System, attr) ==
            ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(system_dir) == nullptr);

    attr.system_save_data_id = 0;
    attr.type = FileSys::SaveDataType::Cache;
    FileSys::VirtualDir cache_dir{};
    REQUIRE(controller.CreateSaveData(&cache_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(cache_dir) == nullptr);

    attr.type = FileSys::SaveDataType::Temporary;
    FileSys::VirtualDir temp_dir{};
    REQUIRE(controller.CreateSaveData(&temp_dir, FileSys::SaveDataSpaceId::Temporary, attr) ==
            ResultSuccess);
    CHECK(std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(temp_dir) == nullptr);
}

TEST_CASE("TransactionalSaveDirectory uses per-file COW without copying untouched files",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-cow"};
    const auto live_dir = temp / "0100000000050000";
    const auto journal_dir = temp / ".lichii_save_journal";
    const auto work_dir = journal_dir / "0100000000050000.work";

    std::string two_mb(2 * 1024 * 1024, '\0');
    for (std::size_t i = 0; i < two_mb.size(); ++i) {
        two_mb[i] = static_cast<char>((i * 31 + 7) & 0xFF);
    }
    WriteHostFile(live_dir / "untouched.bin", two_mb);
    WriteHostFile(live_dir / "slot.bin", "ABCD");
    WriteHostFile(live_dir / "a.bin", "alpha");
    WriteHostFile(live_dir / "b.bin", "bravo");
    WriteHostFile(live_dir / "sub" / "c.bin", "charlie");

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
    auto slot = tx->GetFile("slot.bin");
    REQUIRE(slot != nullptr);
    const u8 patch = 'X';
    REQUIRE(slot->Write(&patch, 1, 0) == 1);

    REQUIRE(std::filesystem::exists(work_dir));
    CHECK(std::filesystem::exists(work_dir / "slot.bin"));
    CHECK_FALSE(std::filesystem::exists(work_dir / "untouched.bin"));
    CHECK_FALSE(std::filesystem::exists(work_dir / "a.bin"));
    CHECK_FALSE(std::filesystem::exists(work_dir / "b.bin"));
    CHECK_FALSE(std::filesystem::exists(work_dir / "sub"));

    CHECK(ReadVfsFile(tx->GetFile("untouched.bin")) == two_mb);
    CHECK(ReadVfsFile(tx->GetFile("slot.bin")) == "XBCD");

    FileSys::Fsa::IFileSystem fsa{tx, true};
    REQUIRE(fsa.Commit() == ResultSuccess);
    CHECK(ReadHostFile(live_dir / "untouched.bin") == two_mb);
    CHECK(ReadHostFile(live_dir / "slot.bin") == "XBCD");
    CHECK(ReadVfsFile(tx->GetFile("untouched.bin")) == two_mb);
}

TEST_CASE("TransactionalSaveDirectory tolerates external read locks on untouched and target files",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-locks"};
    const auto live_dir = temp / "0100000000060000";
    WriteHostFile(live_dir / "untouched.bin", "untouched-v1");
    WriteHostFile(live_dir / "slot.bin", "slot-v1");

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
    FileSys::Fsa::IFileSystem fsa{tx, true};

    // 1. External read lock on untouched.bin must NOT block committing slot.bin.
    {
        Common::FS::IOFile untouched_lock{live_dir / "untouched.bin", Common::FS::FileAccessMode::Read};
        REQUIRE(untouched_lock.IsOpen());

        WriteVfsFile(tx->GetFile("slot.bin"), "slot-v2");
        REQUIRE(fsa.Commit() == ResultSuccess);
        CHECK(ReadHostFile(live_dir / "slot.bin") == "slot-v2");
    }

    // 2. External read lock on slot.bin itself fails Commit() safely without partial corruption.
    {
        Common::FS::IOFile target_lock{live_dir / "slot.bin", Common::FS::FileAccessMode::Read};
        REQUIRE(target_lock.IsOpen());

        WriteVfsFile(tx->GetFile("slot.bin"), "slot-v3-locked");
        auto added = tx->CreateFile("new.bin");
        WriteVfsFile(added, "orphan-new");

        CHECK(fsa.Commit() != ResultSuccess);
        CHECK(ReadHostFile(live_dir / "slot.bin") == "slot-v2");
        CHECK_FALSE(std::filesystem::exists(live_dir / "new.bin"));
    }

    REQUIRE(fsa.Rollback() == ResultSuccess);
}

TEST_CASE("AtomicReplaceDataDir preserves live saves on failure and swaps cleanly on success",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-atomic-import"};
    const auto prev_save_dir = FS::GetEdenPath(FS::EdenPath::SaveDir);
    FS::SetEdenPath(FS::EdenPath::SaveDir, temp.Path());
    SCOPE_EXIT {
        Tests::RestoreEdenPath(FS::EdenPath::SaveDir, prev_save_dir);
    };

    const std::string user_id = "00000000000000000000000000000001";
    const auto live_saves =
        FrontendCommon::DataManager::GetDataDir(FrontendCommon::DataManager::DataDir::Saves,
                                                user_id);
    WriteHostFile(live_saves / "0100" / "existing.sav", "precious-save");

    // Simulated failure / cancellation mid-way leaves live saves 100% untouched.
    const bool failed = FrontendCommon::DataManager::AtomicReplaceDataDir(
        FrontendCommon::DataManager::DataDir::Saves, user_id,
        [](const std::filesystem::path& staging_dir) {
            WriteHostFile(staging_dir / "0100" / "partial.sav", "half-extracted");
            return false;
        });
    CHECK_FALSE(failed);
    CHECK(ReadHostFile(live_saves / "0100" / "existing.sav") == "precious-save");
    CHECK_FALSE(std::filesystem::exists(live_saves / "0100" / "partial.sav"));

    // Successful import swaps staging into live cleanly with no leftover staging/backup dirs.
    const bool succeeded = FrontendCommon::DataManager::AtomicReplaceDataDir(
        FrontendCommon::DataManager::DataDir::Saves, user_id,
        [](const std::filesystem::path& staging_dir) {
            WriteHostFile(staging_dir / "0200" / "imported.sav", "new-save");
            return true;
        });
    CHECK(succeeded);
    CHECK_FALSE(std::filesystem::exists(live_saves / "0100" / "existing.sav"));
    CHECK(ReadHostFile(live_saves / "0200" / "imported.sav") == "new-save");
}

TEST_CASE("PostCommitCallback enqueues committed User Account saves into SaveVault when enabled",
          "[core][vfs]") {
    ScopedSystemTestContext ctx;
    const Tests::TempDir vault_parent{"lichii-save-vault-hook"};
    const auto prev_eden_dir = FS::GetEdenPath(FS::EdenPath::EdenDir);
    const bool prev_journal = Settings::values.enable_save_journal.GetValue();
    const bool prev_vault = Settings::values.enable_save_vault.GetValue();
    FS::SetEdenPath(FS::EdenPath::EdenDir, vault_parent.Path());
    Service::FileSystem::RegisterSaveVaultPostCommitHook();
    SCOPE_EXIT {
        Common::SaveVault::WaitForPendingSnapshots();
        FileSys::SetSavePostCommitCallback({});
        Settings::values.enable_save_journal.SetValue(prev_journal);
        Settings::values.enable_save_vault.SetValue(prev_vault);
        Tests::RestoreEdenPath(FS::EdenPath::EdenDir, prev_eden_dir);
    };

    Settings::values.enable_save_journal.SetValue(true);
    Settings::values.enable_save_vault.SetValue(false);

    Core::System system{Service::Account::ProfileStorage::Scratch};
    FileSys::RealVfsFilesystem real;
    const auto save_root = real.OpenDirectory(FS::PathToUTF8String(ctx.Directory() / "saves"),
                                              FileSys::OpenMode::ReadWrite);
    constexpr u64 program_id = 0x0100000000010000ULL;
    auto factory = std::make_shared<FileSys::SaveDataFactory>(system, program_id, save_root);
    Service::FileSystem::SaveDataController controller{system, factory};

    FileSys::SaveDataAttribute attr{};
    attr.program_id = program_id;
    attr.type = FileSys::SaveDataType::Account;
    attr.user_id = {0x1111222233334444ULL, 0x5555666677778888ULL};

    FileSys::VirtualDir dir{};
    REQUIRE(controller.CreateSaveData(&dir, FileSys::SaveDataSpaceId::User, attr) == ResultSuccess);
    FileSys::Fsa::IFileSystem save_fs{dir, true};

    const auto vault_root = Common::SaveVault::DefaultVaultRoot();
    const std::string scope_id = "55556666777788881111222233334444";

    // When enable_save_vault is false, committing v0 must not enqueue any snapshot.
    REQUIRE(save_fs.CreateFile(FileSys::Path{"/slot.bin"}, 2) == ResultSuccess);
    {
        FileSys::VirtualFile f0{};
        REQUIRE(save_fs.OpenFile(&f0, FileSys::Path{"/slot.bin"}, FileSys::OpenMode::ReadWrite) ==
                ResultSuccess);
        WriteVfsFile(f0, "v0");
    }
    REQUIRE(save_fs.Commit() == ResultSuccess);
    Common::SaveVault::WaitForPendingSnapshots();
    CHECK(Common::SaveVault::ListSnapshots(vault_root, program_id, scope_id).empty());

    // Enable SaveVault: Commit() on v1 immediately enqueues post-commit snapshot.
    Settings::values.enable_save_vault.SetValue(true);
    {
        FileSys::VirtualFile f1{};
        REQUIRE(save_fs.OpenFile(&f1, FileSys::Path{"/slot.bin"}, FileSys::OpenMode::ReadWrite) ==
                ResultSuccess);
        WriteVfsFile(f1, "v1");
    }
    REQUIRE(save_fs.Commit() == ResultSuccess);
    Common::SaveVault::WaitForPendingSnapshots();

    const auto snaps = Common::SaveVault::ListSnapshots(vault_root, program_id, scope_id);
    REQUIRE(snaps.size() == 1);
    CHECK(snaps.front().trigger == Common::SaveVault::Trigger::AutoCommit);

    // Commit v2 updates live save cleanly.
    {
        FileSys::VirtualFile f2{};
        REQUIRE(save_fs.OpenFile(&f2, FileSys::Path{"/slot.bin"}, FileSys::OpenMode::ReadWrite) ==
                ResultSuccess);
        WriteVfsFile(f2, "v2");
    }
    REQUIRE(save_fs.Commit() == ResultSuccess);
    Common::SaveVault::WaitForPendingSnapshots();

    const auto live_dir =
        std::dynamic_pointer_cast<FileSys::TransactionalSaveDirectory>(dir)->GetLivePath();
    CHECK(ReadHostFile(live_dir / "slot.bin") == "v2");

    // Restoring v1 preserves v2 via PreRestore snapshot and rolls live save back to v1.
    const auto restore = Common::SaveVault::RestoreSnapshot(vault_root, program_id, scope_id,
                                                            snaps.front().id, live_dir);
    REQUIRE(restore.success);
    REQUIRE(restore.pre_restore_snapshot.has_value());
    CHECK(ReadHostFile(live_dir / "slot.bin") == "v1");
    CHECK(Common::SaveVault::ListSnapshots(vault_root, program_id, scope_id).size() == 2);
}
