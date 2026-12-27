// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "tests/core/system_test_context.h"

namespace {

FileSys::VirtualFile MakeVectorFile(const std::string& name, std::string_view payload) {
    return std::make_shared<FileSys::VectorVfsFile>(
        std::vector<u8>{payload.begin(), payload.end()}, name);
}

void WriteDiskFile(const std::filesystem::path& path, std::string_view payload) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    REQUIRE(out.is_open());
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    REQUIRE(out.good());
}

} // namespace

TEST_CASE("ContentProvider: concurrent ManualContentProvider, ExternalContentProvider, and "
          "ContentProviderUnion access",
          "[core][file_sys]") {
    FileSys::ManualContentProvider manual;
    FileSys::ExternalContentProvider external;
    FileSys::ContentProviderUnion provider_union;
    provider_union.SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
    provider_union.SetSlot(FileSys::ContentProviderUnionSlot::External, &external);

    constexpr u64 kBaseTitle = 0x01007EF00011E000ULL;
    const auto dummy_file = MakeVectorFile("program.nca", "nca_bytes");
    const auto empty_dir =
        std::make_shared<FileSys::VectorVfsDirectory>(std::vector<FileSys::VirtualFile>{},
                                                      std::vector<FileSys::VirtualDir>{}, "ext");

    std::atomic<bool> stop{false};
    std::atomic<int> readers_ready{0};
    std::atomic<u64> reader_ops{0};

    auto reader_fn = [&] {
        readers_ready.fetch_add(1, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire)) {
            (void)provider_union.HasEntry(kBaseTitle, FileSys::ContentRecordType::Program);
            (void)provider_union.GetEntryRaw(kBaseTitle, FileSys::ContentRecordType::Program);
            (void)provider_union.GetSlotForEntry(kBaseTitle, FileSys::ContentRecordType::Program);
            (void)provider_union.GetSlotProvider(FileSys::ContentProviderUnionSlot::FrontendManual);
            (void)provider_union.GetExternalProvider();
            (void)provider_union.ListEntriesFilter(FileSys::TitleType::Application,
                                                   FileSys::ContentRecordType::Program,
                                                   std::nullopt);
            (void)provider_union.ListEntriesFilterOrigin(std::nullopt, std::nullopt, std::nullopt,
                                                         kBaseTitle);
            (void)provider_union.GetParentApplicationId(kBaseTitle);
            (void)manual.GetApplicationPath(kBaseTitle);
            (void)manual.ListApplicationFiles();
            (void)manual.ListUpdateVersions(FileSys::GetUpdateTitleID(kBaseTitle));
            (void)manual.GetEntryForVersion(FileSys::GetUpdateTitleID(kBaseTitle),
                                            FileSys::ContentRecordType::Program, 65536);
            (void)external.GetEntryVersion(kBaseTitle);
            (void)external.ListEntriesFilter(std::nullopt, std::nullopt, std::nullopt);
            reader_ops.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::thread reader_a{reader_fn};
    std::thread reader_b{reader_fn};
    while (readers_ready.load(std::memory_order_acquire) < 2) {
        std::this_thread::yield();
    }

    for (u32 iter = 0; iter < 200; ++iter) {
        const u64 tid = kBaseTitle + (static_cast<u64>(iter & 7U) << 12);
        manual.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program, tid,
                        dummy_file);
        manual.AddEntryWithVersion(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                                   FileSys::GetUpdateTitleID(tid), 65536 + iter, "1.0.0",
                                   dummy_file);
        manual.AddApplicationPaths({{tid, "/games/test.nsp"}});
        if ((iter & 0xFU) == 0xFU) {
            provider_union.SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual, nullptr);
            manual.ClearAllEntries();
            manual.ReplaceApplicationPaths({{kBaseTitle, "/games/base.nsp"}});
            provider_union.SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
            external.AddDirectory(empty_dir);
            external.Refresh();
            external.ClearDirectories();
        }
    }

    stop.store(true, std::memory_order_release);
    reader_a.join();
    reader_b.join();

    CHECK(reader_ops.load(std::memory_order_relaxed) > 0);
}

TEST_CASE("PatchManager::PatchExeFS honors SDMC disabled add-on and CreateFactories clears union "
          "slots on overwrite",
          "[core][file_sys]") {
    ScopedSystemTestContext env;
    const auto prev_load = Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir);
    const auto prev_dump = Common::FS::GetEdenPath(Common::FS::EdenPath::DumpDir);
    const auto prev_disabled = Settings::values.disabled_addons;
    const bool prev_dump_exefs = Settings::values.dump_exefs.GetValue();
    const auto prev_ext_dirs = Settings::values.external_content_dirs;

    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::LoadDir, prev_load);
        Common::FS::SetEdenPath(Common::FS::EdenPath::DumpDir, prev_dump);
        Settings::values.disabled_addons = prev_disabled;
        Settings::values.dump_exefs.SetValue(prev_dump_exefs);
        Settings::values.external_content_dirs = prev_ext_dirs;
    };

    const auto load_root = env.Directory() / "load";
    const auto dump_root = env.Directory() / "dump";
    std::filesystem::create_directories(load_root);
    std::filesystem::create_directories(dump_root);
    Common::FS::SetEdenPath(Common::FS::EdenPath::LoadDir, load_root);
    Common::FS::SetEdenPath(Common::FS::EdenPath::DumpDir, dump_root);
    Settings::values.dump_exefs.SetValue(false);
    Settings::values.external_content_dirs.clear();
    Settings::values.disabled_addons.clear();

    constexpr u64 kTitleId = 0x01007EF00011E000ULL;
    const auto sdmc_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SDMCDir);
    WriteDiskFile(sdmc_root / "atmosphere" / "contents" / "01007EF00011E000" / "exefs" / "subsdk1",
                  "sdmc_exefs_payload");
    WriteDiskFile(load_root / "01007EF00011E000" / "LoadMod" / "exefs" / "subsdk2",
                  "load_exefs_payload");

    Core::System system;
    auto vfs = std::make_shared<FileSys::RealVfsFilesystem>();
    auto& fs_controller = system.GetFileSystemController();
    fs_controller.CreateFactories(*vfs, false);

    const auto base_exefs = std::make_shared<FileSys::VectorVfsDirectory>(
        std::vector<FileSys::VirtualFile>{MakeVectorFile("main", "base_main")},
        std::vector<FileSys::VirtualDir>{}, "exefs");

    {
        const FileSys::PatchManager pm{kTitleId, fs_controller, system.GetContentProvider()};
        const auto patched = pm.PatchExeFS(base_exefs, false);
        REQUIRE(patched != nullptr);
        CHECK(patched->GetFile("main") != nullptr);
        CHECK(patched->GetFile("subsdk1") != nullptr);
        CHECK(patched->GetFile("subsdk2") != nullptr);
    }

    {
        Settings::values.disabled_addons[kTitleId] = {"SDMC"};
        const FileSys::PatchManager pm{kTitleId, fs_controller, system.GetContentProvider()};
        const auto patched = pm.PatchExeFS(base_exefs, false);
        REQUIRE(patched != nullptr);
        CHECK(patched->GetFile("main") != nullptr);
        CHECK(patched->GetFile("subsdk1") == nullptr);
        CHECK(patched->GetFile("subsdk2") != nullptr);
    }

    // Concurrent ContentProviderUnion queries while CreateFactories(..., overwrite=true) resets
    // BIS/SDMC/External factories must never dereference a destroyed RegisteredCache.
    std::atomic<bool> stop{false};
    std::atomic<bool> reader_started{false};
    std::thread union_reader{[&] {
        reader_started.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire)) {
            (void)system.GetContentProvider().ListEntriesFilter(std::nullopt, std::nullopt,
                                                                std::nullopt);
            (void)system.GetContentProvider().HasEntry(kTitleId,
                                                       FileSys::ContentRecordType::Program);
            if (const auto* as_union = system.GetContentProvider().AsUnion()) {
                (void)as_union->GetSlotForEntry(kTitleId, FileSys::ContentRecordType::Program);
            }
        }
    }};
    while (!reader_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    for (int i = 0; i < 30; ++i) {
        fs_controller.CreateFactories(*vfs, true);
    }
    stop.store(true, std::memory_order_release);
    union_reader.join();
}
