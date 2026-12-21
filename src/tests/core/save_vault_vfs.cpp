// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/file.h"
#include "common/fs/fs_types.h"
#include "common/fs/fs_util.h"
#include "common/save_vault.h"
#include "core/core.h"
#include "core/file_sys/fssrv/fssrv_sf_path.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "tests/common/temp_dir.h"

namespace {

namespace fs = std::filesystem;
namespace SaveVault = Common::SaveVault;

constexpr u64 TestTitleId = 0x01007EF00011E000ULL;
constexpr std::string_view TestScope = "00112233445566778899AABBCCDDEEFF"; // pragma: allowlist secret

std::string ReadHostBinaryFile(const fs::path& path) {
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Read,
                            Common::FS::FileType::BinaryFile);
    REQUIRE(file.IsOpen());
    const u64 sz = file.GetSize();
    std::string out(static_cast<std::size_t>(sz), '\0');
    if (sz > 0) {
        REQUIRE(file.ReadSpan<u8>(std::span<u8>(reinterpret_cast<u8*>(out.data()), out.size())) ==
                sz);
    }
    return out;
}

} // namespace

TEST_CASE("Service::FileSystem::IFile serializes Read, GetSize, and destructor flushes with WriteEpoch",
          "[core][save_vault]") {
    const Tests::TempDir tmp{"lichii-save-vault-fsp"};
    const fs::path live = tmp / "live_fsp";
    const fs::path vault = tmp / "vault_fsp";
    std::error_code mkdir_ec;
    fs::create_directories(live, mkdir_ec);
    REQUIRE(!mkdir_ec);

    Core::System system{};
    FileSys::RealVfsFilesystem real_vfs;
    const auto vfs_dir =
        real_vfs.OpenDirectory(Common::FS::PathToUTF8String(live), FileSys::OpenMode::ReadWrite);
    REQUIRE(vfs_dir != nullptr);

    const auto epoch = SaveVault::GetWriteEpoch(live);
    REQUIRE(epoch != nullptr);

    Service::FileSystem::IFileSystem fsp_fs{
        system,
        vfs_dir,
        {},
        true,
        [&vault, &live] {
            SaveVault::EnqueueAutoSnapshot(vault, TestTitleId, TestScope, live,
                                           SaveVault::SnapshotOptions{.min_auto_interval_ms = 0});
        },
        epoch};
    const auto guest_path = FileSys::Sf::Path::Encode("/state.sav");
    REQUIRE(fsp_fs.CreateFile(guest_path, 0, 4) == ResultSuccess);

    // 1. Pure read-only handle when no writable handle is open does NOT serialize reads
    //    and must not block while a snapshot holds a shared lock on epoch->live_mutex.
    std::shared_ptr<Service::FileSystem::IFile> early_ro_file;
    REQUIRE(fsp_fs.OpenFile(&early_ro_file, guest_path,
                            static_cast<u32>(FileSys::OpenMode::Read)) == ResultSuccess);
    REQUIRE(early_ro_file != nullptr);
    CHECK_FALSE(early_ro_file->ShouldSerializeReadWithEpoch());

    {
        std::shared_ptr<Service::FileSystem::IFile> ro_file;
        REQUIRE(fsp_fs.OpenFile(&ro_file, guest_path,
                                static_cast<u32>(FileSys::OpenMode::Read)) == ResultSuccess);
        REQUIRE(ro_file != nullptr);
        CHECK_FALSE(ro_file->ShouldSerializeReadWithEpoch());

        std::shared_lock<std::shared_mutex> snapshot_shared_lk{epoch->live_mutex};
        s64 ro_size = -1;
        std::array<u8, 4> ro_buf{};
        s64 ro_read = -1;
        std::thread ro_worker([&] {
            CHECK(ro_file->GetSize(&ro_size) == ResultSuccess);
            CHECK(ro_file->Read(FileSys::ReadOption::None, &ro_read, 0, std::span<u8>{ro_buf},
                                static_cast<s64>(ro_buf.size())) == ResultSuccess);
            ro_file.reset();
        });
        ro_worker.join();
        CHECK(ro_size == 4);
        CHECK(ro_read == 4);
    }

    // 2. Opening a writable handle causes BOTH early_ro_file (opened before rw_file) and
    //    shared_ro (opened after rw_file) plus rw_file itself to serialize Read, GetSize,
    //    and ~IFile() behind snapshot shared_lock until rw_file flushes & closes.
    std::shared_ptr<Service::FileSystem::IFile> rw_file;
    REQUIRE(fsp_fs.OpenFile(&rw_file, guest_path,
                            static_cast<u32>(FileSys::OpenMode::ReadWrite |
                                             FileSys::OpenMode::AllowAppend)) == ResultSuccess);
    REQUIRE(rw_file != nullptr);
    CHECK(rw_file->ShouldSerializeReadWithEpoch());
    CHECK(early_ro_file->ShouldSerializeReadWithEpoch());

    {
        std::shared_ptr<Service::FileSystem::IFile> shared_ro;
        REQUIRE(fsp_fs.OpenFile(&shared_ro, guest_path,
                                static_cast<u32>(FileSys::OpenMode::Read)) == ResultSuccess);
        REQUIRE(shared_ro != nullptr);
        CHECK(shared_ro->ShouldSerializeReadWithEpoch());
    }

    const std::array<u8, 4> payload_a{'A', 'B', 'C', 'D'};
    REQUIRE(rw_file->Write(std::span<const u8>{payload_a}, FileSys::WriteOption::None, 0,
                           static_cast<s64>(payload_a.size())) == ResultSuccess);

    // 2a. IFile::GetSize (which implicitly flushes dirty FILE* buffers) waits for snapshot lock.
    {
        std::shared_lock<std::shared_mutex> snapshot_shared_lk{epoch->live_mutex};
        const u64 gen_before = epoch->generation.load(std::memory_order_acquire);
        std::atomic<bool> started{false};
        std::atomic<bool> finished{false};
        s64 queried_size = 0;
        std::thread worker([&] {
            started.store(true, std::memory_order_release);
            CHECK(rw_file->GetSize(&queried_size) == ResultSuccess);
            finished.store(true, std::memory_order_release);
        });
        while (!started.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{15});
        CHECK_FALSE(finished.load(std::memory_order_acquire));
        snapshot_shared_lk.unlock();
        worker.join();
        CHECK(finished.load(std::memory_order_acquire));
        CHECK(queried_size == 4);
        CHECK(epoch->generation.load(std::memory_order_acquire) >= gen_before + 2);
    }

    // 2b. IFile::Read on writable handle (fseeko + fread) waits for snapshot lock.
    const std::array<u8, 4> payload_b{'E', 'F', 'G', 'H'};
    REQUIRE(rw_file->Write(std::span<const u8>{payload_b}, FileSys::WriteOption::None, 0,
                           static_cast<s64>(payload_b.size())) == ResultSuccess);
    {
        std::shared_lock<std::shared_mutex> snapshot_shared_lk{epoch->live_mutex};
        const u64 gen_before = epoch->generation.load(std::memory_order_acquire);
        std::atomic<bool> started{false};
        std::atomic<bool> finished{false};
        std::array<u8, 4> read_buf{};
        s64 read_bytes = 0;
        std::thread worker([&] {
            started.store(true, std::memory_order_release);
            CHECK(rw_file->Read(FileSys::ReadOption::None, &read_bytes, 0, std::span<u8>{read_buf},
                                static_cast<s64>(read_buf.size())) == ResultSuccess);
            finished.store(true, std::memory_order_release);
        });
        while (!started.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{15});
        CHECK_FALSE(finished.load(std::memory_order_acquire));
        snapshot_shared_lk.unlock();
        worker.join();
        CHECK(finished.load(std::memory_order_acquire));
        CHECK(read_bytes == 4);
        CHECK(read_buf == payload_b);
        CHECK(epoch->generation.load(std::memory_order_acquire) >= gen_before + 2);
    }

    // 2c. ~IFile() (explicit Flush + backend reset / fclose) waits for snapshot lock.
    const std::array<u8, 4> payload_c{'W', 'X', 'Y', 'Z'};
    REQUIRE(rw_file->Write(std::span<const u8>{payload_c}, FileSys::WriteOption::None, 0,
                           static_cast<s64>(payload_c.size())) == ResultSuccess);
    {
        std::shared_lock<std::shared_mutex> snapshot_shared_lk{epoch->live_mutex};
        const u64 gen_before = epoch->generation.load(std::memory_order_acquire);
        std::atomic<bool> started{false};
        std::atomic<bool> finished{false};
        std::thread worker([moved_file = std::move(rw_file), &started, &finished]() mutable {
            started.store(true, std::memory_order_release);
            moved_file.reset();
            finished.store(true, std::memory_order_release);
        });
        while (!started.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{15});
        CHECK_FALSE(finished.load(std::memory_order_acquire));
        snapshot_shared_lk.unlock();
        worker.join();
        CHECK(finished.load(std::memory_order_acquire));
        CHECK(epoch->generation.load(std::memory_order_acquire) >= gen_before + 2);
    }

    CHECK_FALSE(early_ro_file->ShouldSerializeReadWithEpoch());

    // 3. IFileSystem::Commit releases ScopedWriteEpoch before calling on_commit
    //    (EnqueueAutoSnapshot), capturing the "WXYZ" bytes even while early_ro_file stays open.
    REQUIRE(fsp_fs.Commit() == ResultSuccess);
    REQUIRE(SaveVault::WaitForPendingSnapshots(std::chrono::milliseconds{5'000}));
    const auto committed_snaps = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    REQUIRE(committed_snaps.size() == 1);
    CHECK(committed_snaps.front().total_bytes == 4);

    early_ro_file.reset();
    CHECK(ReadHostBinaryFile(live / "state.sav") == "WXYZ");
}
