// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#endif

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fsa/fs_i_filesystem.h"
#include "core/file_sys/savedata_factory.h"
#include "core/file_sys/transactional_save_directory.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/filesystem/fsp/fs_i_multi_commit_manager.h"
#include "core/hle/service/filesystem/fsp/fsp_types.h"
#include "core/hle/service/filesystem/save_data_controller.h"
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
    FS::IOFile file{path, FS::FileAccessMode::Read, FS::FileType::BinaryFile,
                    FS::FileShareFlag::ShareReadWrite};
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
    CHECK_FALSE(prev_enable);
    Settings::values.enable_save_journal.SetValue(false);
    FileSys::SaveDataAttribute attr{};
    attr.program_id = 0x0100000000010000ULL;
    attr.type = FileSys::SaveDataType::Account;
    FileSys::VirtualDir disabled_dir{};
    REQUIRE(controller.CreateSaveData(&disabled_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK_FALSE(disabled_dir->SupportsTwoPhaseCommit());

    // 2. When enabled, wrap ONLY Account and Device (not System/Cache/Temp or NoJournal).
    Settings::values.enable_save_journal.SetValue(true);

    FileSys::VirtualDir account_dir{};
    REQUIRE(controller.CreateSaveData(&account_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK(account_dir->SupportsTwoPhaseCommit());

    attr.type = FileSys::SaveDataType::Device;
    FileSys::VirtualDir device_dir{};
    REQUIRE(controller.CreateSaveData(&device_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK(device_dir->SupportsTwoPhaseCommit());

    // NoJournal Account save is not wrapped on create, EnsureSaveData (PreserveExisting), or reopen.
    FileSys::SaveDataAttribute no_journal_attr{};
    no_journal_attr.program_id = 0x0100000000099999ULL;
    no_journal_attr.type = FileSys::SaveDataType::Account;
    FileSys::VirtualDir no_journal_create{};
    REQUIRE(controller.CreateSaveData(
                &no_journal_create, FileSys::SaveDataSpaceId::User, no_journal_attr,
                Service::FileSystem::SaveDataController::JournalMode::NoJournal) == ResultSuccess);
    CHECK_FALSE(no_journal_create->SupportsTwoPhaseCommit());
    FileSys::VirtualDir ensure_save_dir{};
    REQUIRE(controller.CreateSaveData(&ensure_save_dir, FileSys::SaveDataSpaceId::User,
                                      no_journal_attr) == ResultSuccess);
    CHECK_FALSE(ensure_save_dir->SupportsTwoPhaseCommit());
    FileSys::VirtualDir no_journal_open{};
    REQUIRE(controller.OpenSaveData(&no_journal_open, FileSys::SaveDataSpaceId::User,
                                    no_journal_attr) == ResultSuccess);
    CHECK_FALSE(no_journal_open->SupportsTwoPhaseCommit());

    attr.type = FileSys::SaveDataType::System;
    attr.system_save_data_id = 0x8000000000000010ULL;
    FileSys::VirtualDir system_dir{};
    REQUIRE(controller.CreateSaveData(&system_dir, FileSys::SaveDataSpaceId::System, attr) ==
            ResultSuccess);
    CHECK_FALSE(system_dir->SupportsTwoPhaseCommit());

    attr.system_save_data_id = 0;
    attr.type = FileSys::SaveDataType::Cache;
    FileSys::VirtualDir cache_dir{};
    REQUIRE(controller.CreateSaveData(&cache_dir, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK_FALSE(cache_dir->SupportsTwoPhaseCommit());

    attr.type = FileSys::SaveDataType::Temporary;
    FileSys::VirtualDir temp_dir{};
    REQUIRE(controller.CreateSaveData(&temp_dir, FileSys::SaveDataSpaceId::Temporary, attr) ==
            ResultSuccess);
    CHECK_FALSE(temp_dir->SupportsTwoPhaseCommit());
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

    // 2. On Windows, an external read handle on slot.bin prevents replacement and triggers rollback.
#ifdef _WIN32
    {
        Common::FS::IOFile target_lock{live_dir / "slot.bin", Common::FS::FileAccessMode::Read};
        REQUIRE(target_lock.IsOpen());

        WriteVfsFile(tx->GetFile("slot.bin"), "slot-v3-locked");
        auto added = tx->CreateFile("new.bin");
        WriteVfsFile(added, "orphan-new");

        CHECK(fsa.Commit() != ResultSuccess);
        CHECK(ReadHostFile(live_dir / "slot.bin") == "slot-v2");
        CHECK_FALSE(std::filesystem::exists(live_dir / "new.bin"));
        REQUIRE(fsa.Rollback() == ResultSuccess);
    }
#endif

    // 3. Portable partial-commit rollback: fail publishing the second file after the first succeeds.
    {
        WriteVfsFile(tx->GetFile("slot.bin"), "slot-v3-partial");
        auto added = tx->CreateFile("z_new.bin");
        WriteVfsFile(added, "orphan-new");

        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view rel) {
                return point == FileSys::SaveJournalFaultPoint::PublishReplace &&
                       rel == "z_new.bin";
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        CHECK(fsa.Commit() != ResultSuccess);
        CHECK(ReadHostFile(live_dir / "slot.bin") == "slot-v2");
        CHECK_FALSE(std::filesystem::exists(live_dir / "z_new.bin"));
    }

    REQUIRE(fsa.Rollback() == ResultSuccess);
}

TEST_CASE("TransactionalSaveDirectory recovers file-to-directory replacement and retains journal on restore failure",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-file-to-dir"};
    const auto live_dir = temp / "0100000000070000";
    const auto journal_dir = temp / ".lichii_save_journal";
    const auto prev_dir = journal_dir / "0100000000070000.prev";
    const auto committing = journal_dir / "0100000000070000.committing";

    WriteHostFile(live_dir / "slot", "committed-slot-bytes");

    // 1. Interrupted prepare where committed file `slot` was replaced by empty directory `slot`.
    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        REQUIRE(tx->DeleteFile("slot"));
        REQUIRE(tx->CreateSubdirectory("slot") != nullptr);
        REQUIRE(tx->PrepareCommit(101) == ResultSuccess);
        REQUIRE(std::filesystem::is_directory(live_dir / "slot"));
        REQUIRE(std::filesystem::exists(committing));
        REQUIRE(std::filesystem::exists(prev_dir / "slot"));
    }

    // Reopen simulates crash recovery after PrepareCommit without FinalizeCommit.
    {
        auto recovered = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK_FALSE(recovered->HasRecoveryFailed());
        CHECK(std::filesystem::is_regular_file(live_dir / "slot"));
        CHECK(ReadHostFile(live_dir / "slot") == "committed-slot-bytes");
        CHECK(ReadVfsFile(recovered->GetFile("slot")) == "committed-slot-bytes");
        CHECK_FALSE(std::filesystem::exists(committing));
        CHECK_FALSE(std::filesystem::exists(prev_dir));
    }

    // 2. Restore failure retains journal (.committing + .prev), and next reopen completes recovery.
    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        REQUIRE(tx->DeleteFile("slot"));
        auto dir = tx->CreateSubdirectory("slot");
        REQUIRE(dir != nullptr);
        WriteVfsFile(dir->CreateFile("child.dat"), "staged-child");
        REQUIRE(tx->PrepareCommit(102) == ResultSuccess);
    }

    {
        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view rel) {
                return point == FileSys::SaveJournalFaultPoint::RestoreReplace && rel == "slot";
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        auto failed_recover = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK(failed_recover->HasRecoveryFailed());
        CHECK(std::filesystem::exists(committing));
        CHECK(std::filesystem::exists(prev_dir / "slot"));
        CHECK(failed_recover->CommitDirectory() != ResultSuccess);
    }

    // Clearing fault and reopening finishes restoring `slot` and cleans up the journal.
    auto retry_recover = FileSys::TransactionalSaveDirectory::Create(live_dir);
    CHECK_FALSE(retry_recover->HasRecoveryFailed());
    CHECK(std::filesystem::is_regular_file(live_dir / "slot"));
    CHECK(ReadHostFile(live_dir / "slot") == "committed-slot-bytes");
    CHECK_FALSE(std::filesystem::exists(committing));
    CHECK_FALSE(std::filesystem::exists(prev_dir));
}

TEST_CASE("TransactionalSaveDirectory reverts file-to-directory replacement and propagates revert/finalize failures",
          "[core][vfs]") {
    ScopedSystemTestContext ctx;
    Core::System system{Service::Account::ProfileStorage::Scratch};

    const auto save1_dir = ctx.Directory() / "save_f2d";
    const auto journal_dir = ctx.Directory() / ".lichii_save_journal";
    const auto prev_dir = journal_dir / "save_f2d.prev";
    const auto committing = journal_dir / "save_f2d.committing";
    WriteHostFile(save1_dir / "slot", "slot-original");

    auto tx1 = FileSys::TransactionalSaveDirectory::Create(save1_dir);
    REQUIRE(tx1->DeleteFile("slot"));
    REQUIRE(tx1->CreateSubdirectory("slot") != nullptr);

    const Service::FileSystem::SizeGetter zero_sizes{[] { return 0ULL; }, [] { return 0ULL; }};
    auto fs1 = std::make_shared<Service::FileSystem::IFileSystem>(system, tx1, zero_sizes, true);
    auto failing_fs = std::make_shared<Service::FileSystem::IFileSystem>(
        system, std::make_shared<FailingCommitDirectory>(), zero_sizes, true);

    Service::FileSystem::IMultiCommitManager manager{system};

    // 1. Failing revert preserves journal and propagates failure; retry succeeds.
    {
        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view rel) {
                return point == FileSys::SaveJournalFaultPoint::RestoreReplace && rel == "slot";
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        REQUIRE(manager.Add(fs1) == ResultSuccess);
        REQUIRE(manager.Add(failing_fs) == ResultSuccess);
        CHECK(manager.Commit() != ResultSuccess);
        CHECK(std::filesystem::exists(committing));
        CHECK(std::filesystem::exists(prev_dir / "slot"));
    }

    // Retry Commit after clearing fault restores `slot` from retained .prev before committing new state.
    REQUIRE(manager.Add(fs1) == ResultSuccess);
    REQUIRE(manager.Commit() == ResultSuccess);
    CHECK(std::filesystem::is_directory(save1_dir / "slot"));

    // 2. Finalize failure on RemoveCommitMarker retains .prev and skips PostCommitCallback;
    //    retrying CommitDirectory after fault clears finishes finalization and fires callback.
    WriteHostFile(save1_dir / "final.bin", "v1");
    auto tx2 = FileSys::TransactionalSaveDirectory::Create(save1_dir);
    WriteVfsFile(tx2->GetFile("final.bin"), "v2");
    bool callback_fired = false;
    FileSys::SetSavePostCommitCallback(
        [&](const std::filesystem::path&, const FileSys::SaveTransactionMeta&) {
            callback_fired = true;
        });
    FileSys::SetSaveJournalFaultHookForTest(
        [](FileSys::SaveJournalFaultPoint point, std::string_view) {
            return point == FileSys::SaveJournalFaultPoint::RemoveCommitMarker;
        });
    SCOPE_EXIT {
        FileSys::SetSavePostCommitCallback(nullptr);
        FileSys::SetSaveJournalFaultHookForTest(nullptr);
    };

    CHECK(tx2->CommitDirectory() != ResultSuccess);
    CHECK_FALSE(callback_fired);
    CHECK(std::filesystem::exists(committing));
    CHECK(std::filesystem::exists(prev_dir / "final.bin"));
    CHECK(tx2->IsDirty());

    FileSys::SetSaveJournalFaultHookForTest(nullptr);
    REQUIRE(tx2->CommitDirectory() == ResultSuccess);
    CHECK(callback_fired);
    CHECK_FALSE(std::filesystem::exists(committing));
    CHECK_FALSE(std::filesystem::exists(prev_dir));
    CHECK_FALSE(tx2->IsDirty());
}

TEST_CASE("TransactionalSaveDirectory preserves tombstones, freezes prepared mutations, and enforces commit ownership",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-tombstones-owner"};
    const auto live_dir = temp / "0100000000080000";
    WriteHostFile(live_dir / "file_slot", "file-v1");
    WriteHostFile(live_dir / "dir_slot" / "nested.bin", "dir-v1");
    WriteHostFile(live_dir / "data.bin", "v1");

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);

    // File -> Delete -> CreateDir -> DeleteDir must NOT resurrect live `file_slot`.
    REQUIRE(tx->DeleteFile("file_slot"));
    REQUIRE(tx->CreateSubdirectory("file_slot") != nullptr);
    REQUIRE(tx->DeleteSubdirectory("file_slot"));
    CHECK(tx->GetFile("file_slot") == nullptr);
    CHECK(tx->GetSubdirectory("file_slot") == nullptr);

    // Dir -> Delete -> CreateFile -> DeleteFile must NOT resurrect live `dir_slot`.
    REQUIRE(tx->DeleteSubdirectoryRecursive("dir_slot"));
    REQUIRE(tx->CreateFile("dir_slot") != nullptr);
    REQUIRE(tx->DeleteFile("dir_slot"));
    CHECK(tx->GetFile("dir_slot") == nullptr);
    CHECK(tx->GetSubdirectory("dir_slot") == nullptr);

    // Prepare with owner 42: reject mutations and reject direct CommitDirectory or wrong-owner Finalize.
    auto data_file = tx->GetFile("data.bin");
    WriteVfsFile(data_file, "v2");
    REQUIRE(tx->PrepareCommit(42) == ResultSuccess);

    const u8 extra = '!';
    CHECK(data_file->Write(&extra, 1, 0) == 0);
    CHECK(tx->CreateFile("blocked.bin") == nullptr);
    CHECK(tx->CommitDirectory() != ResultSuccess);
    CHECK(tx->FinalizeCommit(99) != ResultSuccess);
    CHECK_FALSE(tx->RevertPreparedCommit(99));

    REQUIRE(tx->FinalizeCommit(42) == ResultSuccess);
    CHECK(ReadHostFile(live_dir / "data.bin") == "v2");
    CHECK_FALSE(std::filesystem::exists(live_dir / "file_slot"));
    CHECK_FALSE(std::filesystem::exists(live_dir / "dir_slot"));
}

TEST_CASE("IMultiCommitManager shared decision recovers both saves consistently", "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-multi-decision"};
    const auto save_a = temp / "save_a";
    const auto save_b = temp / "save_b";
    WriteHostFile(save_a / "a.bin", "a-v1");
    WriteHostFile(save_b / "b.bin", "b-v1");

    {
        auto tx_a = FileSys::TransactionalSaveDirectory::Create(save_a);
        auto tx_b = FileSys::TransactionalSaveDirectory::Create(save_b);
        WriteVfsFile(tx_a->GetFile("a.bin"), "a-v2");
        WriteVfsFile(tx_b->GetFile("b.bin"), "b-v2");

        const u64 tx_id = 777;
        const auto decision = tx_a->GetCommitDecisionPath(tx_id);
        REQUIRE(tx_a->PrepareCommit(tx_id, decision) == ResultSuccess);
        REQUIRE(tx_b->PrepareCommit(tx_id, decision) == ResultSuccess);
        REQUIRE(tx_a->RecordCommitDecision(
                    tx_id, {tx_a->GetCommitMarkerPath(), tx_b->GetCommitMarkerPath()}) ==
                ResultSuccess);
        // Simulate crash after finalizing save_a but before finalizing save_b.
        REQUIRE(tx_a->FinalizeCommit(tx_id) == ResultSuccess);
    }

    auto reopened_a = FileSys::TransactionalSaveDirectory::Create(save_a);
    auto reopened_b = FileSys::TransactionalSaveDirectory::Create(save_b);
    CHECK(ReadHostFile(save_a / "a.bin") == "a-v2");
    CHECK(ReadHostFile(save_b / "b.bin") == "b-v2");
    CHECK(ReadVfsFile(reopened_b->GetFile("b.bin")) == "b-v2");
}

TEST_CASE("SaveDataController recovers pending journal even when save journaling is disabled",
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

    Settings::values.enable_save_journal.SetValue(true);
    FileSys::SaveDataAttribute attr{};
    attr.program_id = 0x0100000000010000ULL;
    attr.type = FileSys::SaveDataType::Account;
    FileSys::VirtualDir dir{};
    REQUIRE(controller.CreateSaveData(&dir, FileSys::SaveDataSpaceId::User, attr) == ResultSuccess);
    WriteVfsFile(dir->CreateFile("slot.bin"), "v1");
    REQUIRE(dir->CommitDirectory() == ResultSuccess);
    WriteVfsFile(dir->GetFile("slot.bin"), "v2-interrupted");
    REQUIRE(dir->PrepareCommit(505) == ResultSuccess);
    dir.reset();

    // Disable journaling before reopening: pending recovery must still restore v1!
    Settings::values.enable_save_journal.SetValue(false);
    FileSys::VirtualDir reopened{};
    REQUIRE(controller.OpenSaveData(&reopened, FileSys::SaveDataSpaceId::User, attr) ==
            ResultSuccess);
    CHECK_FALSE(reopened->SupportsTwoPhaseCommit());
    CHECK(ReadVfsFile(reopened->GetFile("slot.bin")) == "v1");
}

TEST_CASE("RealVfsDirectory RenameSubdirectory keeps open file handles readable and handles non-canonical paths",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-real-rename"};
    FileSys::RealVfsFilesystem real;
    const auto root_path = temp / "root";
    WriteHostFile(root_path / "a" / "f.bin", "hello-rename");

    auto root = real.OpenDirectory(FS::PathToUTF8String(root_path), FileSys::OpenMode::ReadWrite);
    REQUIRE(root != nullptr);
    auto file = root->GetFileRelative("a/f.bin");
    REQUIRE(file != nullptr);
    CHECK(ReadVfsFile(file) == "hello-rename");

    REQUIRE(root->RenameSubdirectory("a", "b"));
    CHECK(ReadVfsFile(file) == "hello-rename");

    // Non-canonical backing_vfs path (dot component, plus 8.3 short path on Windows).
    const auto live_dir = temp / "0100000000090000";
    WriteHostFile(live_dir / "main.bin", "v1");
    std::filesystem::path alt_path = temp.Path() / "." / "0100000000090000" / "main.bin";
#ifdef _WIN32
    const auto wpath = (live_dir / "main.bin").native();
    const DWORD needed = GetShortPathNameW(wpath.c_str(), nullptr, 0);
    if (needed > 0) {
        std::wstring short_buf(needed, L'\0');
        const DWORD len = GetShortPathNameW(wpath.c_str(), short_buf.data(), needed);
        if (len > 0) {
            short_buf.resize(len);
            alt_path = std::filesystem::path{short_buf};
        }
    }
#endif
    auto ext_reader = real.OpenFile(FS::PathToUTF8String(alt_path));
    REQUIRE(ext_reader != nullptr);
    CHECK(ReadVfsFile(ext_reader) == "v1");

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir, &real);
    WriteVfsFile(tx->GetFile("main.bin"), "v2");
    REQUIRE(tx->CommitDirectory() == ResultSuccess);
    CHECK(ReadHostFile(live_dir / "main.bin") == "v2");
}

TEST_CASE("TransactionalSaveDirectory rejects wrong-type manifest and unreadable decision without rollback",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-bad-json"};
    const auto live_dir = temp / "01000000000A0000";
    const auto journal_dir = temp / ".lichii_save_journal";
    const auto prev_dir = journal_dir / "01000000000A0000.prev";
    const auto committing = journal_dir / "01000000000A0000.committing";
    WriteHostFile(live_dir / "data.bin", "new-or-live");
    WriteHostFile(prev_dir / "data.bin", "old-backup");

    // 1. Wrong-type manifest version ("2" string instead of number) must fail recovery safely.
    WriteHostFile(committing, R"({"version":"2","tx_id":1,"prev_files":["data.bin"]})");
    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK(tx->HasRecoveryFailed());
        CHECK(std::filesystem::exists(committing));
        CHECK(std::filesystem::exists(prev_dir / "data.bin"));
        CHECK(tx->GetDirectoryRelative("") == nullptr);
    }

    // 2. Corrupt/empty shared commit decision must NOT be treated as absent (no rollback).
    const auto decision_path = journal_dir / "multi_000000000000002a.committed";
    nlohmann::json manifest;
    manifest["version"] = 2;
    manifest["tx_id"] = 42;
    manifest["decision_file"] = FS::PathToUTF8String(decision_path);
    manifest["prev_files"] = std::vector<std::string>{"data.bin"};
    manifest["created_files"] = std::vector<std::string>{};
    manifest["created_dirs"] = std::vector<std::string>{};
    manifest["removed_dirs"] = std::vector<std::string>{};
    const auto manifest_str =
        manifest.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);

    WriteHostFile(decision_path, "");
    WriteHostFile(committing, manifest_str);
    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK(tx->HasRecoveryFailed());
        CHECK(ReadHostFile(live_dir / "data.bin") == "new-or-live");
        CHECK(std::filesystem::exists(committing));
        CHECK(std::filesystem::exists(prev_dir / "data.bin"));
    }

    // 3. Valid matching decision with the same manifest must succeed recovery and clean up.
    nlohmann::json decision;
    decision["version"] = 1;
    decision["tx_id"] = 42;
    decision["committed"] = true;
    decision["markers"] = std::vector<std::string>{FS::PathToUTF8String(committing)};
    WriteHostFile(decision_path,
                  decision.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK_FALSE(tx->HasRecoveryFailed());
        CHECK(ReadHostFile(live_dir / "data.bin") == "new-or-live");
        CHECK_FALSE(std::filesystem::exists(committing));
        CHECK_FALSE(std::filesystem::exists(prev_dir));
        CHECK_FALSE(std::filesystem::exists(decision_path));
    }
}

TEST_CASE("TransactionalSaveDirectory restores safely before publication and on repeated recovery",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-prepub-restore"};
    const auto journal_dir = temp / ".lichii_save_journal";

    // 1. Planned creation `slot` where live still has nonempty directory `slot/old.bin`.
    {
        const auto live_dir = temp / "save_dir_to_file";
        const auto committing = journal_dir / "save_dir_to_file.committing";
        WriteHostFile(live_dir / "slot" / "old.bin", "keep-old");
        WriteHostFile(
            committing,
            R"({"version":2,"tx_id":10,"prev_files":[],"created_files":["slot"],"created_dirs":[],"removed_dirs":["slot"]})");

        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK_FALSE(tx->HasRecoveryFailed());
        CHECK(std::filesystem::is_directory(live_dir / "slot"));
        CHECK(ReadHostFile(live_dir / "slot" / "old.bin") == "keep-old");
        CHECK_FALSE(std::filesystem::exists(committing));
    }

    // 2. Planned child `slot/child.dat` where live still has (or already restored) regular file `slot`.
    {
        const auto live_dir = temp / "save_file_to_dir";
        const auto prev_dir = journal_dir / "save_file_to_dir.prev";
        const auto committing = journal_dir / "save_file_to_dir.committing";
        WriteHostFile(live_dir / "slot", "orig-file");
        WriteHostFile(prev_dir / "slot", "orig-file");
        WriteHostFile(
            committing,
            R"({"version":2,"tx_id":11,"prev_files":["slot"],"created_files":["slot/child.dat"],"created_dirs":["slot"],"removed_dirs":[]})");

        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK_FALSE(tx->HasRecoveryFailed());
        CHECK(std::filesystem::is_regular_file(live_dir / "slot"));
        CHECK(ReadHostFile(live_dir / "slot") == "orig-file");
        CHECK_FALSE(std::filesystem::exists(committing));
        CHECK_FALSE(std::filesystem::exists(prev_dir));
    }
}

TEST_CASE("TransactionalSaveDirectory preserves active overlay during rollback recovery retry",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-overlay-retry"};
    const auto live_dir = temp / "01000000000B0000";
    WriteHostFile(live_dir / "a.bin", "a-v1");
    WriteHostFile(live_dir / "b.bin", "b-v1");

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
    WriteVfsFile(tx->GetFile("a.bin"), "a-v2");
    WriteVfsFile(tx->GetFile("b.bin"), "b-v2");

    // Publish a.bin, fail PublishReplace on b.bin, and fail RestoreReplace on a.bin.
    FileSys::SetSaveJournalFaultHookForTest(
        [](FileSys::SaveJournalFaultPoint point, std::string_view rel) {
            return (point == FileSys::SaveJournalFaultPoint::PublishReplace && rel == "b.bin") ||
                   (point == FileSys::SaveJournalFaultPoint::RestoreReplace && rel == "a.bin");
        });
    SCOPE_EXIT {
        FileSys::SetSaveJournalFaultHookForTest(nullptr);
    };

    CHECK(tx->CommitDirectory() != ResultSuccess);
    CHECK(tx->HasRecoveryFailed());

    // Clear fault and retry CommitDirectory: must recover a.bin WITHOUT deleting .work,
    // then publish both a-v2 and b-v2!
    FileSys::SetSaveJournalFaultHookForTest(nullptr);
    REQUIRE(tx->CommitDirectory() == ResultSuccess);
    CHECK_FALSE(tx->HasRecoveryFailed());
    CHECK_FALSE(tx->IsDirty());
    CHECK(ReadHostFile(live_dir / "a.bin") == "a-v2");
    CHECK(ReadHostFile(live_dir / "b.bin") == "b-v2");
}

TEST_CASE("IMultiCommitManager retries failed finalization with preserved decision and tx_id",
          "[core][vfs]") {
    ScopedSystemTestContext ctx;
    Core::System system{Service::Account::ProfileStorage::Scratch};

    const auto save1_dir = ctx.Directory() / "mc_retry_1";
    const auto save2_dir = ctx.Directory() / "mc_retry_2";
    WriteHostFile(save1_dir / "a.bin", "a-v1");
    WriteHostFile(save2_dir / "b.bin", "b-v1");

    auto tx1 = FileSys::TransactionalSaveDirectory::Create(save1_dir);
    auto tx2 = FileSys::TransactionalSaveDirectory::Create(save2_dir);
    WriteVfsFile(tx1->GetFile("a.bin"), "a-v2");
    WriteVfsFile(tx2->GetFile("b.bin"), "b-v2");

    const Service::FileSystem::SizeGetter zero_sizes{[] { return 0ULL; }, [] { return 0ULL; }};
    auto fs1 = std::make_shared<Service::FileSystem::IFileSystem>(system, tx1, zero_sizes, true);
    auto fs2 = std::make_shared<Service::FileSystem::IFileSystem>(system, tx2, zero_sizes, true);

    Service::FileSystem::IMultiCommitManager manager{system};
    REQUIRE(manager.Add(fs1) == ResultSuccess);
    REQUIRE(manager.Add(fs2) == ResultSuccess);

    // Fail marker removal only on the second save's finalization.
    std::atomic<int> marker_calls{0};
    FileSys::SetSaveJournalFaultHookForTest(
        [&](FileSys::SaveJournalFaultPoint point, std::string_view) {
            if (point == FileSys::SaveJournalFaultPoint::RemoveCommitMarker) {
                return marker_calls.fetch_add(1) == 1;
            }
            return false;
        });
    SCOPE_EXIT {
        FileSys::SetSaveJournalFaultHookForTest(nullptr);
    };

    CHECK(manager.Commit() != ResultSuccess);
    CHECK(ReadHostFile(save1_dir / "a.bin") == "a-v2");
    CHECK(ReadHostFile(save2_dir / "b.bin") == "b-v2");

    // Clear fault and retry Commit() directly on manager without re-adding.
    FileSys::SetSaveJournalFaultHookForTest(nullptr);
    REQUIRE(manager.Commit() == ResultSuccess);
    CHECK_FALSE(tx1->IsDirty());
    CHECK_FALSE(tx2->IsDirty());
    CHECK_FALSE(std::filesystem::exists(ctx.Directory() / ".lichii_save_journal" /
                                          "mc_retry_2.committing"));
}

TEST_CASE("RealVfsFilesystem invalidates alias sizes and preserves aliased handles across directory rename",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-real-alias"};
    FileSys::RealVfsFilesystem real;
    const auto root_path = temp / "root";
    WriteHostFile(root_path / "a" / "f.bin", "short");

#ifdef _WIN32
    const auto alias_root = temp / "ROOT";
#else
    const auto alias_root = temp / "root_link";
    std::filesystem::create_directory_symlink(root_path, alias_root);
#endif

    // 1. Obtain two size-bearing handles via enumeration using distinct cache keys.
    auto exact_dir = real.OpenDirectory(FS::PathToUTF8String(root_path / "a"));
    auto alias_dir = real.OpenDirectory(FS::PathToUTF8String(alias_root / "a"));
    REQUIRE(exact_dir != nullptr);
    REQUIRE(alias_dir != nullptr);
    const auto exact_files = exact_dir->GetFiles();
    const auto alias_files = alias_dir->GetFiles();
    REQUIRE(exact_files.size() == 1);
    REQUIRE(alias_files.size() == 1);
    auto exact_file = exact_files.front();
    auto alias_file = alias_files.front();
    REQUIRE(exact_file != nullptr);
    REQUIRE(alias_file != nullptr);
    REQUIRE(exact_file != alias_file);
    CHECK(exact_file->GetSize() == 5);
    CHECK(alias_file->GetSize() == 5);

    const auto staging = temp / "staging.bin";
    WriteHostFile(staging, "much-longer-content");
    REQUIRE(!real.ReplaceFileContents(staging, root_path / "a" / "f.bin"));
    CHECK(exact_file->GetSize() == 19);
    CHECK(alias_file->GetSize() == 19);

    // 2. Consecutive RenameDirectory calls across cache-key collision must keep BOTH handles valid.
    auto parent_dir = real.OpenDirectory(FS::PathToUTF8String(root_path), FileSys::OpenMode::ReadWrite);
    REQUIRE(parent_dir != nullptr);
    REQUIRE(parent_dir->RenameSubdirectory("a", "b"));
    CHECK(ReadVfsFile(exact_file) == "much-longer-content");
    CHECK(ReadVfsFile(alias_file) == "much-longer-content");

    REQUIRE(parent_dir->RenameSubdirectory("b", "c"));
    CHECK(ReadVfsFile(exact_file) == "much-longer-content");
    CHECK(ReadVfsFile(alias_file) == "much-longer-content");

    const auto staging2 = temp / "staging2.bin";
    WriteHostFile(staging2, "tiny");
    REQUIRE(!real.ReplaceFileContents(staging2, root_path / "c" / "f.bin"));
    CHECK(exact_file->GetSize() == 4);
    CHECK(alias_file->GetSize() == 4);
}

TEST_CASE("TransactionalSaveDirectory shares pending direct commit owner, blocks raw reopen while prepared, and notifies once on reopen finalization",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-r3-semantics"};

    // 1. Pending direct commit owner in TransactionState lets a new handle finish after failure.
    {
        const auto live_dir = temp / "direct_retry";
        WriteHostFile(live_dir / "slot.bin", "v1");

        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view) {
                return point == FileSys::SaveJournalFaultPoint::RemoveCommitMarker;
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        auto tx_a = FileSys::TransactionalSaveDirectory::Create(live_dir);
        auto tx_b = FileSys::TransactionalSaveDirectory::Create(live_dir);
        WriteVfsFile(tx_a->GetFile("slot.bin"), "v2");
        CHECK(tx_a->CommitDirectory() != ResultSuccess);
        // Raw reopen must remain blocked while shared state is prepared.
        CHECK_FALSE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(live_dir));
        tx_a.reset();

        FileSys::SetSaveJournalFaultHookForTest(nullptr);
        REQUIRE(tx_b->CommitDirectory() == ResultSuccess);
        CHECK_FALSE(tx_b->IsDirty());
        CHECK(ReadHostFile(live_dir / "slot.bin") == "v2");
    }

    // 2. Multi-commit: raw reopen blocked before decision, notifies once when reopen finalizes,
    //    and subsequent manager FinalizeCommit retry does not fire a second callback.
    {
        const auto save_a = temp / "mc_a";
        const auto save_b = temp / "mc_b";
        WriteHostFile(save_a / "a.bin", "a1");
        WriteHostFile(save_b / "b.bin", "b1");

        auto tx_a = FileSys::TransactionalSaveDirectory::Create(save_a);
        auto tx_b = FileSys::TransactionalSaveDirectory::Create(save_b);
        WriteVfsFile(tx_a->GetFile("a.bin"), "a2");
        WriteVfsFile(tx_b->GetFile("b.bin"), "b2");

        const u64 tx_id = 909;
        const auto decision = tx_a->GetCommitDecisionPath(tx_id);
        REQUIRE(tx_a->PrepareCommit(tx_id, decision) == ResultSuccess);
        REQUIRE(tx_b->PrepareCommit(tx_id, decision) == ResultSuccess);

        // Undecided prepared state must block raw reopen.
        CHECK_FALSE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(save_b));

        REQUIRE(tx_a->RecordCommitDecision(
                    tx_id, {tx_a->GetCommitMarkerPath(), tx_b->GetCommitMarkerPath()}) ==
                ResultSuccess);

        int callback_count = 0;
        FileSys::SetSavePostCommitCallback(
            [&](const std::filesystem::path&, const FileSys::SaveTransactionMeta&) {
                ++callback_count;
            });
        SCOPE_EXIT {
            FileSys::SetSavePostCommitCallback(nullptr);
        };

        // Simulate B failing finalization first.
        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view) {
                return point == FileSys::SaveJournalFaultPoint::RemoveCommitMarker;
            });
        CHECK(tx_b->FinalizeCommit(tx_id) != ResultSuccess);
        CHECK(callback_count == 0);

        // Reopen finishes B and notifies once; manager retry succeeds without a second callback.
        FileSys::SetSaveJournalFaultHookForTest(nullptr);
        REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(save_b));
        CHECK(callback_count == 1);
        REQUIRE(tx_b->FinalizeCommit(tx_id) == ResultSuccess);
        CHECK(callback_count == 1);
        REQUIRE(tx_a->FinalizeCommit(tx_id) == ResultSuccess);
        CHECK(callback_count == 2);
    }
}

TEST_CASE("TransactionalSaveDirectory retries live dir sync, orphan prev barriers, post-marker rollback guard, and aliased file rename",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-r4-polish"};

    // 1. Thread PRRT_kwDOVeLPD87EITNg: retry live dir sync even if created file/dir is already gone.
    {
        const auto canonical_root =
            FS::RemoveTrailingSeparators(std::filesystem::weakly_canonical(temp.Path()));
        const auto live_dir = canonical_root / "retry_live_sync";
        WriteHostFile(live_dir / "sub" / "keep.bin", "keep-sub");
        WriteHostFile(live_dir / "sub2" / "keep2.bin", "keep-sub2");

        bool publish_failed = false;
        bool fail_sync_once = true;
        FileSys::SetSaveJournalFaultHookForTest(
            [&](FileSys::SaveJournalFaultPoint point, std::string_view rel) {
                if (point == FileSys::SaveJournalFaultPoint::PublishReplace &&
                    rel == "z_fail.bin") {
                    publish_failed = true;
                    return true;
                }
                if (publish_failed && fail_sync_once &&
                    point == FileSys::SaveJournalFaultPoint::SyncDirectory) {
                    if (rel.ends_with("/sub")) {
                        fail_sync_once = false;
                        return true;
                    }
                }
                return false;
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        WriteVfsFile(tx->CreateFileRelative("sub/new.bin"), "new-sub");
        REQUIRE(tx->CreateDirectoryRelative("sub2/new_dir") != nullptr);
        WriteVfsFile(tx->CreateFileRelative("z_fail.bin"), "fail");
        CHECK(tx->CommitDirectory() != ResultSuccess);
        CHECK(tx->HasRecoveryFailed());
        CHECK_FALSE(std::filesystem::exists(live_dir / "sub" / "new.bin"));
        CHECK_FALSE(std::filesystem::exists(live_dir / "sub2" / "new_dir"));
        tx.reset();

        std::vector<std::string> synced_dirs;
        FileSys::SetSaveJournalFaultHookForTest(
            [&](FileSys::SaveJournalFaultPoint point, std::string_view path) {
                if (point == FileSys::SaveJournalFaultPoint::SyncDirectory) {
                    synced_dirs.emplace_back(path);
                }
                return false;
            });

        REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(live_dir));
        const auto normalize_fwd = [](const std::filesystem::path& p) {
            auto s = FS::PathToUTF8String(p);
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        };
        const auto sub_utf8 = normalize_fwd(live_dir / "sub");
        const auto sub2_utf8 = normalize_fwd(live_dir / "sub2");
        CHECK(std::find(synced_dirs.begin(), synced_dirs.end(), sub_utf8) != synced_dirs.end());
        CHECK(std::find(synced_dirs.begin(), synced_dirs.end(), sub2_utf8) != synced_dirs.end());
        CHECK(ReadHostFile(live_dir / "sub" / "keep.bin") == "keep-sub");
        CHECK(ReadHostFile(live_dir / "sub2" / "keep2.bin") == "keep-sub2");
    }

    // 2. Thread PRRT_kwDOVeLPD87EITNn: retry barriers after orphan .prev restore across reopen.
    {
        const auto canonical_root =
            FS::RemoveTrailingSeparators(std::filesystem::weakly_canonical(temp.Path()));
        const auto parent_dir = canonical_root / "orphan_prev_parent";
        const auto live_dir = parent_dir / "save";
        const auto journal_dir = parent_dir / ".lichii_save_journal";
        const auto prev_dir = journal_dir / "save.prev";
        WriteHostFile(prev_dir / "slot.bin", "restored-v1");

        const auto normalize_fwd = [](const std::filesystem::path& p) {
            auto s = FS::PathToUTF8String(p);
            std::replace(s.begin(), s.end(), '\\', '/');
            return s;
        };
        const auto parent_utf8 = normalize_fwd(parent_dir);
        const auto journal_utf8 = normalize_fwd(journal_dir);

        FileSys::SetSaveJournalFaultHookForTest(
            [&](FileSys::SaveJournalFaultPoint point, std::string_view path) {
                return point == FileSys::SaveJournalFaultPoint::SyncDirectory &&
                       path == parent_utf8;
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        CHECK_FALSE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(live_dir));
        CHECK(std::filesystem::exists(live_dir / "slot.bin"));
        CHECK_FALSE(std::filesystem::exists(prev_dir));

        // Fresh recovery object must stay failed while parent barrier still fails.
        {
            auto tx_blocked = FileSys::TransactionalSaveDirectory::Create(live_dir);
            CHECK(tx_blocked->HasRecoveryFailed());
        }

        std::vector<std::string> synced_dirs;
        FileSys::SetSaveJournalFaultHookForTest(
            [&](FileSys::SaveJournalFaultPoint point, std::string_view path) {
                if (point == FileSys::SaveJournalFaultPoint::SyncDirectory) {
                    synced_dirs.emplace_back(path);
                }
                return false;
            });

        REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(live_dir));
        CHECK(std::find(synced_dirs.begin(), synced_dirs.end(), journal_utf8) != synced_dirs.end());
        CHECK(std::find(synced_dirs.begin(), synced_dirs.end(), parent_utf8) != synced_dirs.end());

        auto tx_ok = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK_FALSE(tx_ok->HasRecoveryFailed());
        CHECK(ReadHostFile(live_dir / "slot.bin") == "restored-v1");
    }

    // 3. Thread PRRT_kwDOVeLPD87EITNq: reject rollback after commit marker removal is durable.
    {
        const auto live_dir = temp / "no_rollback_after_marker";
        WriteHostFile(live_dir / "a.bin", "a1");
        WriteHostFile(live_dir / "b.bin", "b1");

        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view) {
                return point == FileSys::SaveJournalFaultPoint::RemoveBackupDir;
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        WriteVfsFile(tx->GetFile("a.bin"), "a2");
        WriteVfsFile(tx->GetFile("b.bin"), "b2");
        CHECK(tx->CommitDirectory() != ResultSuccess);

        // Commit marker was durably removed; rollback and new mutations must be rejected.
        CHECK(tx->RollbackDirectory() == FileSys::ResultTargetLocked);
        CHECK(tx->CreateFile("c.bin") == nullptr);
        CHECK(ReadHostFile(live_dir / "a.bin") == "a2");
        CHECK(ReadHostFile(live_dir / "b.bin") == "b2");

        FileSys::SetSaveJournalFaultHookForTest(nullptr);
        REQUIRE(tx->CommitDirectory() == ResultSuccess);
        CHECK_FALSE(tx->IsDirty());
        CHECK(ReadHostFile(live_dir / "a.bin") == "a2");
        CHECK(ReadHostFile(live_dir / "b.bin") == "b2");
    }

    // 4. Thread PRRT_kwDOVeLPD87EITNu: keep both retained handles valid on file rename after merge.
    {
        FileSys::RealVfsFilesystem real;
        const auto root_path = temp / "vfs_file_rename";
        WriteHostFile(root_path / "a" / "f.bin", "payload-r4");
        WriteHostFile(root_path / "a" / "existing.bin", "occupied");

#ifdef _WIN32
        const auto alias_root = temp / "VFS_FILE_RENAME";
#else
        const auto alias_root = temp / "vfs_file_rename_link";
        std::filesystem::create_directory_symlink(root_path, alias_root);
#endif

        auto exact_dir = real.OpenDirectory(FS::PathToUTF8String(root_path / "a"));
        auto alias_dir = real.OpenDirectory(FS::PathToUTF8String(alias_root / "a"));
        REQUIRE(exact_dir != nullptr);
        REQUIRE(alias_dir != nullptr);
        auto exact_file = exact_dir->GetFile("f.bin");
        auto alias_file = alias_dir->GetFile("f.bin");
        REQUIRE(exact_file != nullptr);
        REQUIRE(alias_file != nullptr);
        REQUIRE(exact_file != alias_file);

        auto parent_dir =
            real.OpenDirectory(FS::PathToUTF8String(root_path), FileSys::OpenMode::ReadWrite);
        REQUIRE(parent_dir != nullptr);
        REQUIRE(parent_dir->RenameSubdirectory("a", "b"));

        // Failed rename leaves both retained paths unchanged.
        CHECK_FALSE(exact_file->Rename("existing.bin"));
        CHECK(ReadVfsFile(exact_file) == "payload-r4");
        CHECK(ReadVfsFile(alias_file) == "payload-r4");

        // Successful rename updates both the indexed and unindexed retained handles.
        REQUIRE(exact_file->Rename("g.bin"));
        CHECK(ReadVfsFile(exact_file) == "payload-r4");
        CHECK(ReadVfsFile(alias_file) == "payload-r4");

        // Renaming through the other handle while both are retained also keeps both valid.
        REQUIRE(alias_file->Rename("h.bin"));
        CHECK(ReadVfsFile(exact_file) == "payload-r4");
        CHECK(ReadVfsFile(alias_file) == "payload-r4");
    }
}

TEST_CASE("TransactionalSaveDirectory round-5 finalization, rollback cleanup, orphan sync, and VFS symlink rename guards",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-r5"};
    const auto canonical_root =
        FS::RemoveTrailingSeparators(std::filesystem::weakly_canonical(temp.Path()));
    const auto normalize_fwd = [](const std::filesystem::path& p) {
        auto s = FS::PathToUTF8String(p);
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    };

    // 1. PRRT_kwDOVeLPD87ErAFs: block rollback once finalization unlinks the marker even if sync fails.
    {
        const auto r5_root = canonical_root / "post_unlink_sync_fail";
        const auto live_dir = r5_root / "save";
        const auto journal_dir = r5_root / ".lichii_save_journal";
        const auto prev_dir = journal_dir / "save.prev";
        const auto committing = journal_dir / "save.committing";
        const auto journal_utf8 = normalize_fwd(journal_dir);
        WriteHostFile(live_dir / "a.bin", "a1");
        WriteHostFile(live_dir / "b.bin", "b1");

        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        WriteVfsFile(tx->GetFile("a.bin"), "a2");
        WriteVfsFile(tx->GetFile("b.bin"), "b2");

        bool fail_post_unlink_sync = false;
        FileSys::SetSaveJournalFaultHookForTest(
            [&](FileSys::SaveJournalFaultPoint point, std::string_view path) {
                return fail_post_unlink_sync &&
                       point == FileSys::SaveJournalFaultPoint::SyncDirectory &&
                       path == journal_utf8;
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        REQUIRE(tx->PrepareCommit(601) == ResultSuccess);
        fail_post_unlink_sync = true;
        CHECK(tx->FinalizeCommit(601) != ResultSuccess);
        CHECK_FALSE(std::filesystem::exists(committing));
        CHECK(std::filesystem::exists(prev_dir / "a.bin"));
        CHECK_FALSE(tx->RevertPreparedCommit(601));
        CHECK(tx->RollbackDirectory() == FileSys::ResultTargetLocked);

        fail_post_unlink_sync = false;
        REQUIRE(tx->FinalizeCommit(601) == ResultSuccess);
        CHECK_FALSE(std::filesystem::exists(prev_dir));
        CHECK(ReadHostFile(live_dir / "a.bin") == "a2");
        CHECK(ReadHostFile(live_dir / "b.bin") == "b2");
    }

    // 2. PRRT_kwDOVeLPD87ErAFg: retry backup cleanup without repeating a completed rollback.
    {
        const auto r5_root = canonical_root / "revert_cleanup_retry";
        const auto live_dir = r5_root / "save";
        const auto prev_dir = r5_root / ".lichii_save_journal" / "save.prev";
        WriteHostFile(live_dir / "a.bin", "a1");
        WriteHostFile(live_dir / "b.bin", "b1");

        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        WriteVfsFile(tx->GetFile("a.bin"), "a2");
        WriteVfsFile(tx->GetFile("b.bin"), "b2");
        REQUIRE(tx->PrepareCommit(701) == ResultSuccess);

        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view) {
                return point == FileSys::SaveJournalFaultPoint::RemoveBackupDir;
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        CHECK_FALSE(tx->RevertPreparedCommit(701));
        CHECK(ReadHostFile(live_dir / "a.bin") == "a1");
        CHECK(ReadHostFile(live_dir / "b.bin") == "b1");
        // Simulate partial recursive removal of .prev before failure.
        std::filesystem::remove(prev_dir / "a.bin");

        FileSys::SetSaveJournalFaultHookForTest(nullptr);
        REQUIRE(tx->RevertPreparedCommit(701));
        CHECK_FALSE(std::filesystem::exists(prev_dir));
        CHECK(ReadHostFile(live_dir / "a.bin") == "a1");
        CHECK(ReadHostFile(live_dir / "b.bin") == "b1");
    }

    // 3. PRRT_kwDOVeLPD87ErAF8: keep unreadable shared decision on cleanup retry.
    {
        const auto r5_root = canonical_root / "unreadable_decision_retry";
        const auto save_a = r5_root / "save_a";
        const auto save_b = r5_root / "save_b";
        WriteHostFile(save_a / "a.bin", "a1");
        WriteHostFile(save_b / "b.bin", "b1");

        auto tx_a = FileSys::TransactionalSaveDirectory::Create(save_a);
        auto tx_b = FileSys::TransactionalSaveDirectory::Create(save_b);
        WriteVfsFile(tx_a->GetFile("a.bin"), "a2");
        WriteVfsFile(tx_b->GetFile("b.bin"), "b2");

        const u64 tx_id = 808;
        const auto decision = tx_a->GetCommitDecisionPath(tx_id);
        REQUIRE(tx_a->PrepareCommit(tx_id, decision) == ResultSuccess);
        REQUIRE(tx_b->PrepareCommit(tx_id, decision) == ResultSuccess);
        REQUIRE(tx_a->RecordCommitDecision(
                    tx_id, {tx_a->GetCommitMarkerPath(), tx_b->GetCommitMarkerPath()}) ==
                ResultSuccess);

        int callback_count = 0;
        FileSys::SetSavePostCommitCallback(
            [&](const std::filesystem::path&, const FileSys::SaveTransactionMeta&) {
                ++callback_count;
            });
        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view) {
                return point == FileSys::SaveJournalFaultPoint::RemoveBackupDir;
            });
        SCOPE_EXIT {
            FileSys::SetSavePostCommitCallback(nullptr);
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        CHECK(tx_b->FinalizeCommit(tx_id) != ResultSuccess);
        CHECK(callback_count == 0);

        // Corrupt/truncate decision while A still has its marker; B's local retry must keep it.
        WriteHostFile(std::filesystem::path{FS::ToU8String(decision)}, "");
        FileSys::SetSaveJournalFaultHookForTest(nullptr);
        REQUIRE(tx_b->CommitDirectory() == ResultSuccess);
        CHECK(callback_count == 1);
        CHECK(std::filesystem::exists(std::filesystem::path{FS::ToU8String(decision)}));
        CHECK(std::filesystem::exists(std::filesystem::path{FS::ToU8String(tx_a->GetCommitMarkerPath())}));
    }

    // 4. PRRT_kwDOVeLPD87ErAF1: reopen finishes local cleanup after shared decision is removed.
    {
        const auto r5_root = canonical_root / "reopen_after_decision_removed";
        const auto save_a = r5_root / "save_a";
        const auto save_b = r5_root / "save_b";
        WriteHostFile(save_a / "a.bin", "a1");
        WriteHostFile(save_b / "b.bin", "b1");

        auto tx_a = FileSys::TransactionalSaveDirectory::Create(save_a);
        auto tx_b = FileSys::TransactionalSaveDirectory::Create(save_b);
        WriteVfsFile(tx_a->GetFile("a.bin"), "a2");
        WriteVfsFile(tx_b->GetFile("b.bin"), "b2");

        const u64 tx_id = 809;
        const auto decision = tx_a->GetCommitDecisionPath(tx_id);
        REQUIRE(tx_a->PrepareCommit(tx_id, decision) == ResultSuccess);
        REQUIRE(tx_b->PrepareCommit(tx_id, decision) == ResultSuccess);
        REQUIRE(tx_a->RecordCommitDecision(
                    tx_id, {tx_a->GetCommitMarkerPath(), tx_b->GetCommitMarkerPath()}) ==
                ResultSuccess);

        int callback_count = 0;
        FileSys::SetSavePostCommitCallback(
            [&](const std::filesystem::path&, const FileSys::SaveTransactionMeta&) {
                ++callback_count;
            });
        FileSys::SetSaveJournalFaultHookForTest(
            [](FileSys::SaveJournalFaultPoint point, std::string_view) {
                return point == FileSys::SaveJournalFaultPoint::RemoveBackupDir;
            });
        SCOPE_EXIT {
            FileSys::SetSavePostCommitCallback(nullptr);
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        CHECK(tx_b->FinalizeCommit(tx_id) != ResultSuccess);
        CHECK(callback_count == 0);

        FileSys::SetSaveJournalFaultHookForTest(nullptr);
        REQUIRE(tx_a->FinalizeCommit(tx_id) == ResultSuccess);
        tx_a->ClearCommitDecision(tx_id);
        CHECK(callback_count == 1);
        CHECK_FALSE(std::filesystem::exists(std::filesystem::path{FS::ToU8String(decision)}));

        REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(save_b));
        CHECK(callback_count == 2);
        REQUIRE(tx_b->FinalizeCommit(tx_id) == ResultSuccess);
        CHECK(callback_count == 2);
    }

    // 5. PRRT_kwDOVeLPD87ErAFm: orphan .prev restore leaves .prev in place if pre-rename journal sync fails.
    {
        const auto parent_dir = canonical_root / "orphan_pre_rename_sync_fail";
        const auto live_dir = parent_dir / "save";
        const auto journal_dir = parent_dir / ".lichii_save_journal";
        const auto prev_dir = journal_dir / "save.prev";
        const auto journal_utf8 = normalize_fwd(journal_dir);
        WriteHostFile(prev_dir / "slot.bin", "restored-v1");

        FileSys::SetSaveJournalFaultHookForTest(
            [&](FileSys::SaveJournalFaultPoint point, std::string_view path) {
                return point == FileSys::SaveJournalFaultPoint::SyncDirectory &&
                       path == journal_utf8;
            });
        SCOPE_EXIT {
            FileSys::SetSaveJournalFaultHookForTest(nullptr);
        };

        CHECK_FALSE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(live_dir));
        CHECK(std::filesystem::exists(prev_dir / "slot.bin"));
        CHECK_FALSE(std::filesystem::exists(live_dir));

        FileSys::SetSaveJournalFaultHookForTest(nullptr);
        REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(live_dir));
        CHECK(ReadHostFile(live_dir / "slot.bin") == "restored-v1");
        CHECK_FALSE(std::filesystem::exists(prev_dir));
    }

#ifndef _WIN32
    // 6. PRRT_kwDOVeLPD87ErAGC: symlink rename rekeys handles for the symlink entry, not its target.
    {
        FileSys::RealVfsFilesystem real;
        const auto sym_root = canonical_root / "vfs_symlink_rename";
        WriteHostFile(sym_root / "target.bin", "target-data");
        std::filesystem::create_symlink(sym_root / "target.bin", sym_root / "link.bin");

        auto h_target = real.OpenFile(FS::PathToUTF8String(sym_root / "target.bin"),
                                      FileSys::OpenMode::ReadWrite);
        auto h_link = real.OpenFile(FS::PathToUTF8String(sym_root / "link.bin"),
                                    FileSys::OpenMode::ReadWrite);
        REQUIRE(h_target != nullptr);
        REQUIRE(h_link != nullptr);
        REQUIRE(h_link->Rename("moved.bin"));
        CHECK(ReadVfsFile(h_target) == "target-data");
        REQUIRE(h_target->Rename("target2.bin"));
        CHECK(std::filesystem::exists(sym_root / "target2.bin"));
        CHECK(std::filesystem::is_symlink(sym_root / "moved.bin"));

        WriteHostFile(sym_root / "real_dir" / "f.bin", "dir-data");
        std::filesystem::create_directory_symlink(sym_root / "real_dir", sym_root / "dir_link");
        auto h_real = real.OpenFile(FS::PathToUTF8String(sym_root / "real_dir" / "f.bin"),
                                    FileSys::OpenMode::ReadWrite);
        auto h_via_link = real.OpenFile(FS::PathToUTF8String(sym_root / "dir_link" / "f.bin"),
                                        FileSys::OpenMode::Read);
        REQUIRE(h_real != nullptr);
        REQUIRE(h_via_link != nullptr);
        REQUIRE(real.RenameDirectory(FS::PathToUTF8String(sym_root / "dir_link"),
                                     FS::PathToUTF8String(sym_root / "moved_dir_link")));
        CHECK(std::filesystem::is_symlink(sym_root / "moved_dir_link"));
        CHECK(ReadVfsFile(h_via_link) == "dir-data");
        REQUIRE(h_real->Rename("g.bin"));
        CHECK(std::filesystem::exists(sym_root / "real_dir" / "g.bin"));
        CHECK(ReadVfsFile(h_real) == "dir-data");
    }
#endif
}

TEST_CASE("Unwrapped RealVfsDirectory CommitDirectory flushes open writable files and exposes live paths",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-real-commit-flush"};
    const auto canonical_root =
        FS::RemoveTrailingSeparators(std::filesystem::weakly_canonical(temp.Path()));
    const auto normalize_fwd = [](const std::filesystem::path& p) {
        auto s = FS::PathToUTF8String(p);
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    };

    // 1. Direct RealVfsDirectory + Fsa::IFileSystem flushes open buffered writes scoped to its root.
    {
        FileSys::RealVfsFilesystem real;
        const auto unwrapped_dir = canonical_root / "unwrapped_save";
        const auto sibling_dir = canonical_root / "sibling_save";
        auto save_dir =
            real.OpenDirectory(FS::PathToUTF8String(unwrapped_dir), FileSys::OpenMode::ReadWrite);
        auto other_dir =
            real.OpenDirectory(FS::PathToUTF8String(sibling_dir), FileSys::OpenMode::ReadWrite);
        REQUIRE(save_dir != nullptr);
        REQUIRE(other_dir != nullptr);

        CHECK_FALSE(save_dir->SupportsTwoPhaseCommit());
        CHECK(save_dir->GetLivePath() == unwrapped_dir);
        CHECK(save_dir->GetFullPath() == normalize_fwd(unwrapped_dir));
        CHECK(FailingCommitDirectory{}.GetLivePath().empty());

        FileSys::Fsa::IFileSystem save_fsa{save_dir, true};
        auto open_save_file = save_dir->CreateFile("progress.sav");
        auto open_sibling_file = other_dir->CreateFile("sibling.sav");
        REQUIRE(open_save_file != nullptr);
        REQUIRE(open_sibling_file != nullptr);

        constexpr std::string_view payload = "buffered-payload";
        REQUIRE(open_save_file->Write(reinterpret_cast<const u8*>(payload.data()), payload.size(),
                                      0) == payload.size());
        REQUIRE(open_sibling_file->Write(reinterpret_cast<const u8*>(payload.data()),
                                         payload.size(), 0) == payload.size());
        // Still buffered in C stdio before Commit().
        CHECK(std::filesystem::file_size(unwrapped_dir / "progress.sav") == 0);
        CHECK(std::filesystem::file_size(sibling_dir / "sibling.sav") == 0);

        REQUIRE(save_fsa.Commit() == ResultSuccess);
        CHECK(std::filesystem::file_size(unwrapped_dir / "progress.sav") == payload.size());
        CHECK(ReadHostFile(unwrapped_dir / "progress.sav") == payload);
        // Sibling directory handle on the same RealVfsFilesystem remains untouched until its own commit.
        CHECK(std::filesystem::file_size(sibling_dir / "sibling.sav") == 0);
        REQUIRE(other_dir->CommitDirectory() == ResultSuccess);
        CHECK(ReadHostFile(sibling_dir / "sibling.sav") == payload);
    }

    // 2. SaveDataController with journaling disabled or NoJournal flushes open files on Commit().
    {
        ScopedSystemTestContext ctx;
        Core::System system{Service::Account::ProfileStorage::Scratch};
        FileSys::RealVfsFilesystem real;
        const auto save_root = real.OpenDirectory(FS::PathToUTF8String(ctx.Directory() / "saves"),
                                                  FileSys::OpenMode::ReadWrite);
        auto factory =
            std::make_shared<FileSys::SaveDataFactory>(system, 0x0100000000010000ULL, save_root);
        Service::FileSystem::SaveDataController controller{system, factory};

        const bool prev_enable = Settings::values.enable_save_journal.GetValue();
        SCOPE_EXIT {
            Settings::values.enable_save_journal.SetValue(prev_enable);
        };

        Settings::values.enable_save_journal.SetValue(false);
        FileSys::SaveDataAttribute attr{};
        attr.program_id = 0x0100000000010000ULL;
        attr.type = FileSys::SaveDataType::Account;
        FileSys::VirtualDir disabled_dir{};
        REQUIRE(controller.CreateSaveData(&disabled_dir, FileSys::SaveDataSpaceId::User, attr) ==
                ResultSuccess);
        REQUIRE(disabled_dir != nullptr);
        CHECK_FALSE(disabled_dir->SupportsTwoPhaseCommit());
        const auto disabled_live = disabled_dir->GetLivePath();
        REQUIRE_FALSE(disabled_live.empty());

        FileSys::Fsa::IFileSystem disabled_fsa{disabled_dir, true};
        auto open_disabled = disabled_dir->CreateFile("slot.bin");
        REQUIRE(open_disabled != nullptr);
        constexpr std::string_view v1 = "disabled-journal-flush";
        REQUIRE(open_disabled->Write(reinterpret_cast<const u8*>(v1.data()), v1.size(), 0) ==
                v1.size());
        CHECK(std::filesystem::file_size(disabled_live / "slot.bin") == 0);
        REQUIRE(disabled_fsa.Commit() == ResultSuccess);
        CHECK(ReadHostFile(disabled_live / "slot.bin") == v1);

        Settings::values.enable_save_journal.SetValue(true);
        FileSys::SaveDataAttribute no_journal_attr{};
        no_journal_attr.program_id = 0x0100000000077777ULL;
        no_journal_attr.type = FileSys::SaveDataType::Account;
        FileSys::VirtualDir no_journal_dir{};
        REQUIRE(controller.CreateSaveData(
                    &no_journal_dir, FileSys::SaveDataSpaceId::User, no_journal_attr,
                    Service::FileSystem::SaveDataController::JournalMode::NoJournal) ==
                ResultSuccess);
        REQUIRE(no_journal_dir != nullptr);
        CHECK_FALSE(no_journal_dir->SupportsTwoPhaseCommit());
        const auto no_journal_live = no_journal_dir->GetLivePath();
        REQUIRE_FALSE(no_journal_live.empty());

        FileSys::Fsa::IFileSystem no_journal_fsa{no_journal_dir, true};
        auto open_no_journal = no_journal_dir->CreateFile("slot.bin");
        REQUIRE(open_no_journal != nullptr);
        constexpr std::string_view v2 = "no-journal-commit-flush";
        REQUIRE(open_no_journal->Write(reinterpret_cast<const u8*>(v2.data()), v2.size(), 0) ==
                v2.size());
        CHECK(std::filesystem::file_size(no_journal_live / "slot.bin") == 0);
        REQUIRE(no_journal_fsa.Commit() == ResultSuccess);
        CHECK(ReadHostFile(no_journal_live / "slot.bin") == v2);
    }

    // 3. TransactionalSaveDirectory GetLivePath/GetFullPath never leak internal .work staging paths.
    {
        const auto tx_live = canonical_root / "tx_paths";
        WriteHostFile(tx_live / "existing" / "base.bin", "base");
        auto tx = FileSys::TransactionalSaveDirectory::Create(tx_live);
        CHECK(tx->GetLivePath() == tx_live);
        CHECK(tx->GetFullPath() == normalize_fwd(tx_live));

        auto created_sub = tx->CreateDirectoryRelative("staged_dir/nested");
        REQUIRE(created_sub != nullptr);
        WriteVfsFile(created_sub->CreateFile("new.bin"), "staged");
        WriteVfsFile(tx->GetFileRelative("existing/base.bin"), "modified");

        const auto existing_sub = tx->GetDirectoryRelative("existing");
        REQUIRE(existing_sub != nullptr);
        CHECK(existing_sub->GetLivePath() == tx_live / "existing");
        CHECK(existing_sub->GetFullPath() == normalize_fwd(tx_live / "existing"));
        CHECK(created_sub->GetLivePath() == tx_live / "staged_dir" / "nested");
        CHECK(created_sub->GetFullPath() == normalize_fwd(tx_live / "staged_dir" / "nested"));
        CHECK(created_sub->GetFullPath().find(".lichii_save_journal") == std::string::npos);
    }
}

TEST_CASE("TransactionalSaveDirectory tolerates unsupported directory sync filesystems while failing on real I/O faults",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-dirsync-portability"};
    const auto canonical_root =
        FS::RemoveTrailingSeparators(std::filesystem::weakly_canonical(temp.Path()));

#ifdef _WIN32
    const std::array<int, 3> ignorable_errors{
        ERROR_INVALID_FUNCTION,
        ERROR_NOT_SUPPORTED,
        ERROR_ACCESS_DENIED,
    };
    const std::array<int, 3> fatal_errors{
        ERROR_DISK_FULL,
        ERROR_IO_DEVICE,
        ERROR_CRC,
    };
#else
    const std::array<int, 5> ignorable_errors{
        EINVAL,
        ENOTSUP,
        EOPNOTSUPP,
        EROFS,
        EBADF,
    };
    const std::array<int, 2> fatal_errors{
        EIO,
        ENOSPC,
    };
#endif

    SCOPE_EXIT {
        FileSys::SetSaveJournalDirSyncErrorHookForTest(nullptr);
        FileSys::SetSaveJournalFaultHookForTest(nullptr);
    };

    // 1. Non-fatal unsupported directory sync errors (exFAT, FAT32, SMB, Wine, Android FUSE) succeed.
    for (std::size_t i = 0; i < ignorable_errors.size(); ++i) {
        const int err_code = ignorable_errors[i];
        FileSys::SetSaveJournalDirSyncErrorHookForTest(
            [err_code](std::string_view) -> std::optional<int> { return err_code; });

        const auto live_dir = canonical_root / fmt::format("ignorable_{}", i);
        WriteHostFile(live_dir / "slot.bin", "v1");

        {
            auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
            WriteVfsFile(tx->GetFile("slot.bin"), "v2");
            WriteVfsFile(tx->CreateFileRelative("sub/added.bin"), "sub-v2");
            REQUIRE(tx->CommitDirectory() == ResultSuccess);
            CHECK_FALSE(tx->IsDirty());
            CHECK(ReadHostFile(live_dir / "slot.bin") == "v2");
            CHECK(ReadHostFile(live_dir / "sub" / "added.bin") == "sub-v2");

            // Interrupted PrepareCommit also recovers cleanly on unsupported dir-sync mounts.
            WriteVfsFile(tx->GetFile("slot.bin"), "v3-unfinalized");
            REQUIRE(tx->PrepareCommit(1000 + i) == ResultSuccess);
        }

        REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(live_dir));
        auto reopened = FileSys::TransactionalSaveDirectory::Create(live_dir);
        CHECK_FALSE(reopened->HasRecoveryFailed());
        CHECK(ReadHostFile(live_dir / "slot.bin") == "v2");
    }

    // 2. Real directory I/O errors remain fatal and leave committed data intact.
    for (std::size_t i = 0; i < fatal_errors.size(); ++i) {
        const int err_code = fatal_errors[i];
        const auto live_dir = canonical_root / fmt::format("fatal_{}", i);
        WriteHostFile(live_dir / "slot.bin", "v1-safe");

        FileSys::SetSaveJournalDirSyncErrorHookForTest(nullptr);
        auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
        WriteVfsFile(tx->GetFile("slot.bin"), "v2-should-fail");

        FileSys::SetSaveJournalDirSyncErrorHookForTest(
            [err_code](std::string_view) -> std::optional<int> { return err_code; });
        CHECK(tx->CommitDirectory() != ResultSuccess);
        CHECK(ReadHostFile(live_dir / "slot.bin") == "v1-safe");

        FileSys::SetSaveJournalDirSyncErrorHookForTest(nullptr);
        REQUIRE(tx->RollbackDirectory() == ResultSuccess);
        CHECK(ReadHostFile(live_dir / "slot.bin") == "v1-safe");
    }
}

TEST_CASE("TransactionalSaveDirectory non-throwing recursive directory deletion and cleaning",
          "[core][vfs]") {
    const Tests::TempDir temp{"lichii-tx-nonthrowing-del"};
    const auto canonical_root =
        FS::RemoveTrailingSeparators(std::filesystem::weakly_canonical(temp.Path()));
    const auto live_dir = canonical_root / "save_tree";

    WriteHostFile(live_dir / "outside.bin", "keep-outside");
    WriteHostFile(live_dir / "tree" / "root_item.bin", "old-root");
    WriteHostFile(live_dir / "tree" / "lvl1" / "mid.bin", "old-mid");
    WriteHostFile(live_dir / "tree" / "lvl1" / "lvl2" / "deep.bin", "old-deep");
    WriteHostFile(live_dir / "clean_me" / "a" / "b" / "leaf.bin", "clean-leaf");

    auto tx = FileSys::TransactionalSaveDirectory::Create(live_dir);
    WriteVfsFile(tx->CreateFileRelative("tree/lvl1/staged.bin"), "staged-temp");
    WriteVfsFile(tx->GetFileRelative("tree/lvl1/lvl2/deep.bin"), "staged-deep");
    WriteVfsFile(tx->CreateFileRelative("clean_me/staged_clean.bin"), "staged-clean");

    bool deleted_tree = false;
    REQUIRE_NOTHROW(deleted_tree = tx->DeleteSubdirectoryRecursive("tree"));
    REQUIRE(deleted_tree);
    CHECK(tx->GetSubdirectory("tree") == nullptr);
    CHECK(tx->GetFileRelative("tree/root_item.bin") == nullptr);
    CHECK(tx->GetFileRelative("tree/lvl1/mid.bin") == nullptr);
    CHECK(tx->GetFileRelative("tree/lvl1/lvl2/deep.bin") == nullptr);
    CHECK(tx->GetFileRelative("tree/lvl1/staged.bin") == nullptr);

    // Recreating a fresh file under `tree` must not resurrect any deleted live descendants.
    WriteVfsFile(tx->CreateFileRelative("tree/fresh.bin"), "fresh-only");
    CHECK(tx->GetFileRelative("tree/lvl1/lvl2/deep.bin") == nullptr);

    bool cleaned_tree = false;
    REQUIRE_NOTHROW(cleaned_tree = tx->CleanSubdirectoryRecursive("clean_me"));
    REQUIRE(cleaned_tree);
    CHECK(tx->GetSubdirectory("clean_me") != nullptr);
    CHECK(tx->GetFileRelative("clean_me/a/b/leaf.bin") == nullptr);
    CHECK(tx->GetFileRelative("clean_me/staged_clean.bin") == nullptr);

    REQUIRE(tx->CommitDirectory() == ResultSuccess);
    CHECK(ReadHostFile(live_dir / "outside.bin") == "keep-outside");
    CHECK(ReadHostFile(live_dir / "tree" / "fresh.bin") == "fresh-only");
    CHECK_FALSE(std::filesystem::exists(live_dir / "tree" / "root_item.bin"));
    CHECK_FALSE(std::filesystem::exists(live_dir / "tree" / "lvl1"));
    CHECK(std::filesystem::is_directory(live_dir / "clean_me"));
    CHECK_FALSE(std::filesystem::exists(live_dir / "clean_me" / "a"));
    CHECK_FALSE(std::filesystem::exists(live_dir / "clean_me" / "staged_clean.bin"));
}

TEST_CASE("TransactionalSaveDirectory commits and recovers save slots exceeding 260 characters",
          "[core][vfs][long-path]") {
    const Tests::TempDir temp{"lichii-tx-long-path"};
    SCOPE_EXIT {
        void(FS::RemoveDirRecursively(temp.Path()));
    };

    const auto deep_parent = temp.Path() / std::string(120, 'p') / std::string(120, 's');
    const auto slot_a = deep_parent / "0100000000010000";
    const auto slot_b = deep_parent / "0100000000020000";
    REQUIRE(slot_a.native().size() > 260);
    REQUIRE(slot_b.native().size() > 260);

    WriteHostFile(slot_a / "slot.sav", "v1-main");
    WriteHostFile(slot_a / "obsolete.sav", "v1-obsolete");
    WriteHostFile(slot_a / "tree" / "lvl1" / "deep.bin", "v1-deep");
    WriteHostFile(slot_b / "companion.sav", "b-v1");

    FileSys::RealVfsFilesystem real_vfs;
    // Keep open handles on backing RealVfsFilesystem across >260-char publish/delete to verify
    // CloseFilesUnderPath matches and closes long-path handles without leaking \\?\ prefixes.
    const auto held_slot_handle =
        real_vfs.OpenFile(FS::PathToUTF8String(slot_a / "slot.sav"), FileSys::OpenMode::ReadWrite);
    const auto held_obsolete_handle = real_vfs.OpenFile(
        FS::PathToUTF8String(slot_a / "obsolete.sav"), FileSys::OpenMode::ReadWrite);
    REQUIRE(held_slot_handle != nullptr);
    REQUIRE(held_obsolete_handle != nullptr);
    CHECK(ReadVfsFile(held_slot_handle) == "v1-main");

    // 1. COW edit, nested creation, directory rename, recursive delete, and durable commit >260 chars.
    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(slot_a, &real_vfs);
        REQUIRE_FALSE(tx->HasRecoveryFailed());
        CHECK(tx->GetFullPath().find("\\\\?\\") == std::string::npos);
        CHECK(tx->GetFullPath().find("//?/") == std::string::npos);
        const auto live_path_utf8 = FS::PathToUTF8String(tx->GetLivePath());
        CHECK(live_path_utf8.find("\\\\?\\") == std::string::npos);
        CHECK(live_path_utf8.find("//?/") == std::string::npos);

        WriteVfsFile(tx->GetFile("slot.sav"), "v2-committed");
        WriteVfsFile(tx->CreateFileRelative("chapter_01/checkpoint.sav"), "cp-v2");
        REQUIRE(tx->RenameSubdirectory("chapter_01", "chapter_02"));
        REQUIRE(tx->DeleteSubdirectoryRecursive("tree"));
        REQUIRE(tx->DeleteFile("obsolete.sav"));

        const auto entries = tx->GetEntries();
        CHECK(entries.contains("slot.sav"));
        CHECK(entries.contains("chapter_02"));
        CHECK_FALSE(entries.contains("chapter_01"));
        CHECK_FALSE(entries.contains("tree"));
        CHECK_FALSE(entries.contains("obsolete.sav"));

        REQUIRE(tx->CommitDirectory() == ResultSuccess);
        CHECK_FALSE(tx->IsDirty());
    }

    CHECK(ReadHostFile(slot_a / "slot.sav") == "v2-committed");
    CHECK(ReadHostFile(slot_a / "chapter_02" / "checkpoint.sav") == "cp-v2");
    CHECK_FALSE(FS::Exists(slot_a / "obsolete.sav"));
    CHECK_FALSE(FS::Exists(slot_a / "tree"));

    // 2. Interrupted single-slot PrepareCommit >260 chars rolls back cleanly on recovery.
    {
        auto tx = FileSys::TransactionalSaveDirectory::Create(slot_a, &real_vfs);
        WriteVfsFile(tx->GetFile("slot.sav"), "v3-unfinalized");
        WriteVfsFile(tx->CreateFileRelative("partial/temp.bin"), "orphan");
        REQUIRE(tx->DeleteFile("chapter_02/checkpoint.sav"));
        REQUIRE(tx->PrepareCommit(0x4211) == ResultSuccess);
        CHECK(ReadHostFile(slot_a / "slot.sav") == "v3-unfinalized");
        CHECK(FS::Exists(slot_a / "partial" / "temp.bin"));
    }

    REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(slot_a, &real_vfs));
    {
        auto reopened = FileSys::TransactionalSaveDirectory::Create(slot_a, &real_vfs);
        CHECK_FALSE(reopened->HasRecoveryFailed());
        CHECK(ReadVfsFile(reopened->GetFile("slot.sav")) == "v2-committed");
        CHECK(ReadVfsFile(reopened->GetFileRelative("chapter_02/checkpoint.sav")) == "cp-v2");
        CHECK(reopened->GetFileRelative("partial/temp.bin") == nullptr);
    }
    CHECK(ReadHostFile(slot_a / "slot.sav") == "v2-committed");
    CHECK(ReadHostFile(slot_a / "chapter_02" / "checkpoint.sav") == "cp-v2");
    CHECK_FALSE(FS::Exists(slot_a / "partial" / "temp.bin"));

    // 3. Interrupted multi-commit after recorded decision >260 chars finalizes forward on recovery.
    constexpr u64 multi_tx_id = 0x42110002ULL;
    std::filesystem::path decision_file;
    {
        auto tx_a = FileSys::TransactionalSaveDirectory::Create(slot_a, &real_vfs);
        auto tx_b = FileSys::TransactionalSaveDirectory::Create(slot_b, &real_vfs);
        WriteVfsFile(tx_a->GetFile("slot.sav"), "v4-multi-committed");
        WriteVfsFile(tx_b->GetFile("companion.sav"), "b-v4-multi-committed");

        const auto decision_utf8 = tx_a->GetCommitDecisionPath(multi_tx_id);
        decision_file = std::filesystem::path{FS::ToU8String(decision_utf8)};
        REQUIRE(tx_a->PrepareCommit(multi_tx_id, decision_utf8) == ResultSuccess);
        REQUIRE(tx_b->PrepareCommit(multi_tx_id, decision_utf8) == ResultSuccess);
        REQUIRE(tx_a->RecordCommitDecision(
                    multi_tx_id, {tx_a->GetCommitMarkerPath(), tx_b->GetCommitMarkerPath()}) ==
                ResultSuccess);
        REQUIRE(tx_a->FinalizeCommit(multi_tx_id) == ResultSuccess);
        // Simulate crash before tx_b->FinalizeCommit(multi_tx_id) runs.
    }

    CHECK(FS::Exists(decision_file));
    REQUIRE(FileSys::TransactionalSaveDirectory::RecoverPendingJournal(slot_b, &real_vfs));
    CHECK(ReadHostFile(slot_a / "slot.sav") == "v4-multi-committed");
    CHECK(ReadHostFile(slot_b / "companion.sav") == "b-v4-multi-committed");
    CHECK_FALSE(FS::Exists(decision_file));
    CHECK(FS::RemoveDirRecursively(temp.Path()));
}
