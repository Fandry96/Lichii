// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/fs/file.h"
#include "common/fs/fs_types.h"
#include "common/fs/fs_util.h"
#include "common/save_vault.h"
#include "common/scope_exit.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef DeleteFile
#undef DeleteFile
#endif
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#ifdef CopyFile
#undef CopyFile
#endif
#ifdef MoveFile
#undef MoveFile
#endif
#endif

#include "core/core.h"
#include "core/file_sys/fssrv/fssrv_sf_path.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/filesystem/fsp/fs_i_file.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"

namespace {

namespace fs = std::filesystem;
namespace SaveVault = Common::SaveVault;

constexpr u64 TestTitleId = 0x01007EF00011E000ULL;
constexpr std::string_view TestScope = "00112233445566778899AABBCCDDEEFF";
constexpr u64 HourMs = 3'600'000ULL;
constexpr u64 DayMs = 24ULL * HourMs;
constexpr u64 BaseEpochMs = 1'780'000'000'000ULL;

struct TempDirGuard {
    fs::path root;

    TempDirGuard() {
        static std::atomic<u64> seq{1};
        const u64 id = seq.fetch_add(1, std::memory_order_relaxed);
        const auto ticks = static_cast<u64>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        root = fs::temp_directory_path() /
               Common::FS::ToU8String(fmt::format("lichii_save_vault_test_{}_{}", ticks, id));
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);
        REQUIRE(!ec);
    }

    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

void WriteBinaryFile(const fs::path& path, std::string_view content) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    REQUIRE(!ec);
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Write,
                           Common::FS::FileType::BinaryFile);
    REQUIRE(file.IsOpen());
    if (!content.empty()) {
        REQUIRE(file.WriteSpan<u8>(
                    std::span<const u8>(reinterpret_cast<const u8*>(content.data()),
                                        content.size())) == content.size());
    }
    REQUIRE(file.Flush());
    REQUIRE(file.Close());
}

std::string ReadBinaryFile(const fs::path& path) {
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Read,
                           Common::FS::FileType::BinaryFile);
    REQUIRE(file.IsOpen());
    const u64 sz = file.GetSize();
    std::string out(static_cast<std::size_t>(sz), '\0');
    if (sz > 0) {
        REQUIRE(file.ReadSpan<u8>(
                    std::span<u8>(reinterpret_cast<u8*>(out.data()), out.size())) == sz);
    }
    return out;
}

std::vector<fs::path> ListFilesInDir(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
        return out;
    }
    for (fs::directory_iterator it(dir, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            out.push_back(it->path());
        }
    }
    return out;
}

} // namespace

TEST_CASE("SaveVault deduplicates content-addressed zstd blobs across snapshots",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "shared.bin", std::string(4096, 'A'));
    WriteBinaryFile(live / "slot1/progress.sav", "chapter=1;hp=100");

    const SaveVault::SnapshotOptions opts1{.now_ms_override = BaseEpochMs};
    const auto snap1 = SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                                 SaveVault::Trigger::Manual, "Snap 1", opts1);
    REQUIRE(snap1.has_value());
    REQUIRE(snap1->file_count == 2);

    const fs::path blobs_dir = SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "blobs";
    const auto blobs_after_1 = ListFilesInDir(blobs_dir);
    REQUIRE(blobs_after_1.size() == 2);

    // Modify only slot1/progress.sav; shared.bin stays identical.
    WriteBinaryFile(live / "slot1/progress.sav", "chapter=2;hp=85");
    const SaveVault::SnapshotOptions opts2{.now_ms_override = BaseEpochMs + 1'000};
    const auto snap2 = SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                                 SaveVault::Trigger::Manual, "Snap 2", opts2);
    REQUIRE(snap2.has_value());
    REQUIRE(snap2->file_count == 2);

    const auto blobs_after_2 = ListFilesInDir(blobs_dir);
    // Only 1 new blob written (total 3 blobs across 4 file references).
    REQUIRE(blobs_after_2.size() == 3);
}

TEST_CASE("SaveVault suppresses duplicate tree_hash, throttles AutoCommit, and guards empty dirs",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    // Non-existent dir must not crash or create snapshot.
    REQUIRE(!SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                       SaveVault::Trigger::AutoCommit)
                 .has_value());

    // Empty dir (or containing only ignored journal/tmp/.yuzu_save_size files) is skipped on AutoCommit.
    fs::create_directories(live);
    WriteBinaryFile(live / ".lichii_save_journal", "journal-state");
    WriteBinaryFile(live / ".yuzu_save_size", std::string(16, '\0'));
    WriteBinaryFile(live / "pending.tmp", "partial-write");
    REQUIRE(!SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                       SaveVault::Trigger::AutoCommit)
                 .has_value());

    // Real file -> first AutoCommit succeeds.
    WriteBinaryFile(live / "main.sav", "save-v1");
    const SaveVault::SnapshotOptions t0{.min_auto_interval_ms = 30'000,
                                        .now_ms_override = BaseEpochMs};
    const auto s1 = SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                              SaveVault::Trigger::AutoCommit, {}, t0);
    REQUIRE(s1.has_value());
    REQUIRE(s1->file_count == 1);

    // Identical tree_hash even past interval -> suppressed (zero-bloat deduplication).
    const SaveVault::SnapshotOptions t_dup{.min_auto_interval_ms = 30'000,
                                           .now_ms_override = BaseEpochMs + 60'000};
    REQUIRE(!SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                       SaveVault::Trigger::AutoCommit, {}, t_dup)
                 .has_value());

    // Modified file inside min_auto_interval_ms -> throttled.
    WriteBinaryFile(live / "main.sav", "save-v2");
    const SaveVault::SnapshotOptions t_early{.min_auto_interval_ms = 30'000,
                                             .now_ms_override = BaseEpochMs + 10'000};
    REQUIRE(!SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                       SaveVault::Trigger::AutoCommit, {}, t_early)
                 .has_value());

    // Modified file at/past min_auto_interval_ms -> accepted.
    const SaveVault::SnapshotOptions t_ok{.min_auto_interval_ms = 30'000,
                                          .now_ms_override = BaseEpochMs + 30'000};
    const auto s2 = SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                              SaveVault::Trigger::AutoCommit, {}, t_ok);
    REQUIRE(s2.has_value());
    REQUIRE(SaveVault::ListSnapshots(vault, TestTitleId, TestScope).size() == 2);
}

TEST_CASE("SaveVault applies staggered retention, keeps pinned milestones, and collects orphan blobs",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    const u64 now = BaseEpochMs + 30 * DayMs;

    auto make_at = [&](u64 ts_ms, std::string_view payload, std::string_view label = {}) {
        WriteBinaryFile(live / "save.dat", payload);
        const SaveVault::SnapshotOptions opts{
            .min_auto_interval_ms = 0,
            .max_unpinned = 16,
            .now_ms_override = ts_ms,
        };
        auto snap = SaveVault::CreateSnapshot(vault, TestTitleId, TestScope, live,
                                              SaveVault::Trigger::Manual, label, opts);
        REQUIRE(snap.has_value());
        return *snap;
    };

    // Pinned milestone from 3 weeks ago with unique blob that must survive everything.
    const auto pinned_snap = make_at(now - 21 * DayMs, "pinned-milestone-data", "Pinned Boss");
    REQUIRE(SaveVault::SetSnapshotPinnedAndLabel(vault, TestTitleId, TestScope, pinned_snap.id,
                                                 true, "Pinned Boss"));

    // Multiple unpinned in the same week (>7d): only oldest per week bucket should survive.
    const u64 w_base = (now - 14 * DayMs) / (7 * DayMs) * (7 * DayMs);
    const auto w_old = make_at(w_base + 1 * HourMs, "week-oldest");
    const auto w_new = make_at(w_base + 2 * HourMs, "week-newer");

    // Multiple unpinned in the same day within 7d: only oldest per day bucket should survive.
    const u64 d_base = (now - 3 * DayMs) / DayMs * DayMs;
    const auto d_old = make_at(d_base + 1 * HourMs, "day-oldest");
    const auto d_new = make_at(d_base + 5 * HourMs, "day-newer");

    // Multiple unpinned in the same hour within 24h (outside newest 5): oldest per hour survives.
    const u64 h_base = (now - 6 * HourMs) / HourMs * HourMs;
    const auto h_old = make_at(h_base + 10'000, "hour-oldest");
    const auto h_new = make_at(h_base + 40'000, "hour-newer");

    // 5 newest unpinned snapshots in the latest minutes (always kept unconditionally).
    std::vector<std::string> newest5_ids;
    for (int i = 0; i < 5; ++i) {
        const auto s = make_at(now - static_cast<u64>(5 - i) * 60'000ULL,
                               fmt::format("newest-{}", i));
        newest5_ids.push_back(s.id);
    }

    REQUIRE(SaveVault::PruneSnapshots(vault, TestTitleId, TestScope, 16, now));

    const auto remaining = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    std::set<std::string> remaining_ids;
    for (const auto& s : remaining) {
        remaining_ids.insert(s.id);
    }

    REQUIRE(remaining_ids.contains(pinned_snap.id));
    for (const auto& id : newest5_ids) {
        REQUIRE(remaining_ids.contains(id));
    }
    REQUIRE(remaining_ids.contains(h_old.id));
    REQUIRE(!remaining_ids.contains(h_new.id));
    REQUIRE(remaining_ids.contains(d_old.id));
    REQUIRE(!remaining_ids.contains(d_new.id));
    REQUIRE(remaining_ids.contains(w_old.id));
    REQUIRE(!remaining_ids.contains(w_new.id));

    // Orphan blobs from pruned snapshots (h_new, d_new, w_new) were garbage collected.
    const fs::path blobs_dir = SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "blobs";
    const auto blobs = ListFilesInDir(blobs_dir);
    REQUIRE(blobs.size() == remaining.size());
}

TEST_CASE("SaveVault creates PreRestore safety snapshot, supports undo, and fails closed on corruption",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "slot.sav", "v1-original");
    WriteBinaryFile(live / "extra.bin", "v1-extra");
    const auto v1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "v1",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(v1.has_value());

    // Advance live save to v2 (removing extra.bin and adding v2_only.bin).
    std::error_code ec;
    fs::remove(live / "extra.bin", ec);
    WriteBinaryFile(live / "slot.sav", "v2-current");
    WriteBinaryFile(live / "v2_only.bin", "new-file");

    // Restore v1: should automatically create a PreRestore snapshot of v2 first!
    const auto res1 = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, v1->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 10'000});
    REQUIRE(res1.success);
    REQUIRE(res1.pre_restore_snapshot.has_value());
    REQUIRE(res1.pre_restore_snapshot->trigger == SaveVault::Trigger::PreRestore);
    REQUIRE(res1.pre_restore_snapshot->label == "Before restore");

    // Verify live directory matches v1 exactly.
    REQUIRE(ReadBinaryFile(live / "slot.sav") == "v1-original");
    REQUIRE(ReadBinaryFile(live / "extra.bin") == "v1-extra");
    REQUIRE(!fs::exists(live / "v2_only.bin", ec));

    // Undo by restoring the PreRestore snapshot!
    const auto res2 = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, res1.pre_restore_snapshot->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 20'000});
    REQUIRE(res2.success);
    REQUIRE(ReadBinaryFile(live / "slot.sav") == "v2-current");
    REQUIRE(ReadBinaryFile(live / "v2_only.bin") == "new-file");
    REQUIRE(!fs::exists(live / "extra.bin", ec));

    // Corrupt a blob of v1 and attempt restore: must fail closed and leave live (v2) untouched!
    const fs::path corrupt_blob =
        SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "blobs" /
        Common::FS::ToU8String(fmt::format("{}.zst", v1->files.front().hash));
    WriteBinaryFile(corrupt_blob, "not-valid-zstd-payload");

    const auto fail_res = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, v1->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 30'000});
    REQUIRE(!fail_res.success);
    REQUIRE(!fail_res.error.empty());
    REQUIRE(ReadBinaryFile(live / "slot.sav") == "v2-current");
    REQUIRE(ReadBinaryFile(live / "v2_only.bin") == "new-file");
}

TEST_CASE("SaveVault DiffSnapshotAgainstLive computes added, modified, removed, and bytes_delta",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "keep.dat", "12345");     // 5 bytes
    WriteBinaryFile(live / "mod.dat", "aaaa");       // 4 bytes
    WriteBinaryFile(live / "remove.dat", "bbbbbb");  // 6 bytes (total 15 bytes)

    const auto snap = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "base",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(snap.has_value());

    const auto same = SaveVault::DiffSnapshotAgainstLive(vault, TestTitleId, TestScope, snap->id, live);
    REQUIRE(same.has_value());
    REQUIRE(same->added == 0);
    REQUIRE(same->modified == 0);
    REQUIRE(same->removed == 0);
    REQUIRE(same->bytes_delta == 0);

    // Modify mod.dat (+6 bytes), remove remove.dat (-6 bytes), add new.dat (+10 bytes) -> delta +10.
    WriteBinaryFile(live / "mod.dat", "1234567890");
    std::error_code ec;
    fs::remove(live / "remove.dat", ec);
    WriteBinaryFile(live / "new.dat", "0123456789");

    const auto diff = SaveVault::DiffSnapshotAgainstLive(vault, TestTitleId, TestScope, snap->id, live);
    REQUIRE(diff.has_value());
    REQUIRE(diff->added == 1);
    REQUIRE(diff->modified == 1);
    REQUIRE(diff->removed == 1);
    REQUIRE(diff->bytes_delta == 10);
}

TEST_CASE("SaveVault handles invalid UTF-8 labels without throwing and skips scan during AutoCommit throttle",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";
    WriteBinaryFile(live / "slot.sav", "payload-v1");

    const std::string bad_utf8 = "boss-\xFF\xFE-run";
    const auto snap = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, bad_utf8,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(snap.has_value());

    REQUIRE(SaveVault::SetSnapshotPinnedAndLabel(vault, TestTitleId, TestScope, snap->id, true,
                                                 "edited-\x80\xFF-label"));
    const auto listed = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    REQUIRE(listed.size() == 1);
    CHECK(listed.front().pinned);
    CHECK(listed.front().label.find('\xEF') != std::string::npos);

    // First AutoCommit succeeds; subsequent AutoCommit inside 30s interval returns nullopt
    // before scanning/hashing live_save_dir.
    WriteBinaryFile(live / "slot.sav", "payload-v1-auto");
    const auto auto1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::AutoCommit, {},
        SaveVault::SnapshotOptions{.min_auto_interval_ms = 30'000,
                                   .now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(auto1.has_value());

    WriteBinaryFile(live / "slot.sav", "payload-v2");
    const auto throttled = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::AutoCommit, {},
        SaveVault::SnapshotOptions{.min_auto_interval_ms = 30'000,
                                   .now_ms_override = BaseEpochMs + 10'000});
    CHECK_FALSE(throttled.has_value());
}

TEST_CASE("SaveVault EnqueueAutoSnapshot coalesces and completes asynchronously",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";
    const fs::path verify_dir = tmp.root / "verify";

    WriteBinaryFile(live / "save.bin", "async-v1");
    SaveVault::EnqueueAutoSnapshot(
        vault, TestTitleId, TestScope, live,
        SaveVault::SnapshotOptions{.min_auto_interval_ms = 0, .now_ms_override = BaseEpochMs});
    SaveVault::WaitForPendingSnapshots();

    auto snaps = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    REQUIRE(snaps.size() == 1);
    CHECK(snaps.front().trigger == SaveVault::Trigger::AutoCommit);

    // Hold the worker paused until both v2 and v3 updates are queued so coalescing is deterministic.
    const fs::path live_v2 = tmp.root / "live_v2";
    const fs::path live_v3 = tmp.root / "live_v3";
    WriteBinaryFile(live_v2 / "save.bin", "async-v2");
    WriteBinaryFile(live_v3 / "save.bin", "async-v3");

    SaveVault::Detail::SetWorkerPausedForTest(true);
    {
        SCOPE_EXIT {
            SaveVault::Detail::SetWorkerPausedForTest(false);
        };
        SaveVault::EnqueueAutoSnapshot(
            vault, TestTitleId, TestScope, live_v2,
            SaveVault::SnapshotOptions{.min_auto_interval_ms = 0,
                                       .now_ms_override = BaseEpochMs + 1'000});
        SaveVault::EnqueueAutoSnapshot(
            vault, TestTitleId, TestScope, live_v3,
            SaveVault::SnapshotOptions{.min_auto_interval_ms = 0,
                                       .now_ms_override = BaseEpochMs + 2'000});
    }
    SaveVault::WaitForPendingSnapshots();

    snaps = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    REQUIRE(snaps.size() == 2);

    const auto restore =
        SaveVault::RestoreSnapshot(vault, TestTitleId, TestScope, snaps.front().id, verify_dir);
    REQUIRE(restore.success);
    CHECK(ReadBinaryFile(verify_dir / "save.bin") == "async-v3");
}

TEST_CASE("SaveVault distinguishes same-size content in tree_hash and repairs corrupt existing blobs",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "slot", "aa");
    const auto snap_a = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "a",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(snap_a.has_value());

    WriteBinaryFile(live / "slot", "bb");
    const auto snap_b = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "b",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(snap_b.has_value());
    CHECK(snap_a->tree_hash != snap_b->tree_hash);

    // Corrupt snap_b's blob on disk while live still holds "bb", then take a new manual snapshot.
    const fs::path blob_b = SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "blobs" /
                            Common::FS::ToU8String(fmt::format("{}.zst", snap_b->files.front().hash));
    WriteBinaryFile(blob_b, "corrupted-blob-bytes");

    const auto snap_repaired = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "repaired",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
    REQUIRE(snap_repaired.has_value());

    const fs::path verify_dir = tmp.root / "verify";
    const auto res = SaveVault::RestoreSnapshot(vault, TestTitleId, TestScope, snap_repaired->id,
                                                verify_dir);
    REQUIRE(res.success);
    CHECK(ReadBinaryFile(verify_dir / "slot") == "bb");
}

TEST_CASE("SaveVault protects restore target and undo snapshot from retention and preserves excluded live files",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    // Create 16 unpinned snapshots in 16 distinct hourly buckets.
    std::vector<SaveVault::SnapshotMetadata> hourly;
    for (int i = 16; i >= 1; --i) {
        WriteBinaryFile(live / "slot.sav", fmt::format("hour-{}", i));
        const auto s = SaveVault::CreateSnapshot(
            vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, {},
            SaveVault::SnapshotOptions{
                .max_unpinned = 16,
                .now_ms_override = BaseEpochMs + static_cast<u64>(17 - i) * HourMs,
            });
        REQUIRE(s.has_value());
        hourly.push_back(*s);
    }

    // Mutate live save and include a live-only excluded .tmp file, then restore the oldest (hour-16).
    WriteBinaryFile(live / "slot.sav", "current-live");
    WriteBinaryFile(live / "slot.tmp", "temp-journal-payload");
    const auto restore_oldest = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, hourly.front().id, live,
        SaveVault::SnapshotOptions{.max_unpinned = 16,
                                   .now_ms_override = BaseEpochMs + 17 * HourMs});
    REQUIRE(restore_oldest.success);
    REQUIRE(restore_oldest.pre_restore_snapshot.has_value());
    CHECK(ReadBinaryFile(live / "slot.sav") == "hour-16");

    // Verify excluded slot.tmp was preserved in a recovery directory rather than discarded.
    const fs::path recovery_root = SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "recovery";
    REQUIRE(fs::exists(recovery_root));
    bool found_tmp = false;
    for (fs::recursive_directory_iterator it(recovery_root), end; it != end; ++it) {
        if (it->is_regular_file() && it->path().filename() == "slot.tmp") {
            CHECK(ReadBinaryFile(it->path()) == "temp-journal-payload");
            found_tmp = true;
        }
    }
    CHECK(found_tmp);

    // Pinned target with max_unpinned = 0 must still preserve the returned PreRestore undo snapshot.
    REQUIRE(SaveVault::SetSnapshotPinnedAndLabel(vault, TestTitleId, TestScope, hourly.back().id,
                                                 true, "pinned"));
    WriteBinaryFile(live / "slot.sav", "before-zero-cap-restore");
    const auto restore_zero_cap = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, hourly.back().id, live,
        SaveVault::SnapshotOptions{.max_unpinned = 0,
                                   .now_ms_override = BaseEpochMs + 18 * HourMs});
    REQUIRE(restore_zero_cap.success);
    REQUIRE(restore_zero_cap.pre_restore_snapshot.has_value());
    CHECK(ReadBinaryFile(live / "slot.sav") == "hour-1");
    const auto all_after = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    bool undo_present = false;
    for (const auto& s : all_after) {
        if (s.id == restore_zero_cap.pre_restore_snapshot->id) {
            undo_present = true;
        }
    }
    CHECK(undo_present);
}

TEST_CASE("SaveVault skips blob collection when manifest inventory is incomplete",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "save.bin", "keep-me-alive");
    const auto s1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "s1",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(s1.has_value());

    WriteBinaryFile(live / "save.bin", "second-snap");
    const auto s2 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "s2",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(s2.has_value());

    const fs::path scope_dir = SaveVault::ScopeDir(vault, TestTitleId, TestScope);
    const fs::path corrupt_manifest = scope_dir / "manifests" / "unreadable_or_corrupt.json";
    WriteBinaryFile(corrupt_manifest, "{not-valid-json");

    CHECK_FALSE(SaveVault::PruneSnapshots(vault, TestTitleId, TestScope, 16, BaseEpochMs + 2'000));
    REQUIRE(SaveVault::DeleteSnapshot(vault, TestTitleId, TestScope, s2->id));

    const fs::path blob1 =
        scope_dir / "blobs" / Common::FS::ToU8String(fmt::format("{}.zst", s1->files.front().hash));
    CHECK(fs::exists(blob1));
}

TEST_CASE("SaveVault treats manifest filename/id mismatch as incomplete inventory",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "save.bin", "payload-1");
    const auto s1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "s1",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(s1.has_value());

    WriteBinaryFile(live / "save.bin", "payload-2");
    const auto s2 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "s2",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(s2.has_value());

    const fs::path scope_dir = SaveVault::ScopeDir(vault, TestTitleId, TestScope);
    const fs::path orig_manifest = scope_dir / "manifests" / Common::FS::ToU8String(s1->id + ".json");
    const fs::path renamed_manifest = scope_dir / "manifests" / "renamed_manifest.json";
    std::error_code ec;
    fs::rename(orig_manifest, renamed_manifest, ec);
    REQUIRE(!ec);

    CHECK_FALSE(SaveVault::PruneSnapshots(vault, TestTitleId, TestScope, 1, BaseEpochMs + 2'000));
    REQUIRE(SaveVault::DeleteSnapshot(vault, TestTitleId, TestScope, s2->id));

    const fs::path blob1 =
        scope_dir / "blobs" / Common::FS::ToU8String(fmt::format("{}.zst", s1->files.front().hash));
    CHECK(fs::exists(blob1));
}

TEST_CASE("SaveVault AutoCommit repairs unreadable matching snapshot instead of skipping",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "save.bin", "same-content");
    const auto s1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::AutoCommit, {},
        SaveVault::SnapshotOptions{.min_auto_interval_ms = 30'000,
                                   .now_ms_override = BaseEpochMs});
    REQUIRE(s1.has_value());

    const fs::path blob = SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "blobs" /
                          Common::FS::ToU8String(fmt::format("{}.zst", s1->files.front().hash));
    WriteBinaryFile(blob, "corrupted-zstd");

    const auto s2 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::AutoCommit, {},
        SaveVault::SnapshotOptions{.min_auto_interval_ms = 30'000,
                                   .now_ms_override = BaseEpochMs + 60'000});
    REQUIRE(s2.has_value());

    const fs::path verify_dir = tmp.root / "verify";
    const auto res = SaveVault::RestoreSnapshot(vault, TestTitleId, TestScope, s2->id, verify_dir);
    REQUIRE(res.success);
    CHECK(ReadBinaryFile(verify_dir / "save.bin") == "same-content");
}

TEST_CASE("SaveVault coordinates concurrent live writers without sharing violations or torn snapshots",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "a.bin", "A0");
    WriteBinaryFile(live / "b.bin", "B0");

    // Same-thread active ScopedWriteEpoch rejects capture immediately without self-deadlock.
    {
        const SaveVault::ScopedWriteEpoch active_write{SaveVault::GetWriteEpoch(live)};
        const auto overlapped = SaveVault::CreateSnapshot(
            vault, TestTitleId, TestScope, live, SaveVault::Trigger::AutoCommit, {},
            SaveVault::SnapshotOptions{.min_auto_interval_ms = 0,
                                       .now_ms_override = BaseEpochMs});
        CHECK_FALSE(overlapped.has_value());
    }

    // Concurrent writer thread waits for the fast live-read phase, then deletes & renames live
    // files on Windows WHILE the snapshot thread is still in post-read ZSTD/manifest phase!
    std::mutex sync_mu;
    std::condition_variable sync_cv;
    bool in_live_read = false;
    bool release_live_read = false;
    bool writer_entered_critical = false;
    bool writer_finished = false;
    bool writer_saw_live_read_still_holding = false;

    SaveVault::Detail::SetLiveReadHookForTest([&] {
        {
            std::scoped_lock lk{sync_mu};
            in_live_read = true;
        }
        sync_cv.notify_all();
        // Hold the live-dir shared lock briefly so the writer thread contends on ScopedWriteEpoch.
        std::this_thread::sleep_for(std::chrono::milliseconds{40});
        {
            std::scoped_lock lk{sync_mu};
            writer_saw_live_read_still_holding = !writer_entered_critical;
            release_live_read = true;
        }
        sync_cv.notify_all();
    });

    SaveVault::Detail::SetPreVerifyHookForTest([&] {
        // At this point live_mutex MUST already be released, so the writer thread can complete its
        // Windows DeleteFile + RenameFile while we are still inside CreateSnapshot!
        std::unique_lock lk{sync_mu};
        const bool ok = sync_cv.wait_for(lk, std::chrono::seconds{5}, [&] { return writer_finished; });
        CHECK(ok);
    });

    SCOPE_EXIT {
        SaveVault::Detail::SetLiveReadHookForTest({});
        SaveVault::Detail::SetPreVerifyHookForTest({});
    };

    std::error_code writer_del_a_ec;
    std::error_code writer_ren_a_ec;
    std::error_code writer_del_b_ec;
    std::error_code writer_ren_b_ec;

    std::jthread writer([&] {
        {
            std::unique_lock lk{sync_mu};
            sync_cv.wait(lk, [&] { return in_live_read; });
        }
        {
            const SaveVault::ScopedWriteEpoch guard{SaveVault::GetWriteEpoch(live)};
            {
                std::scoped_lock lk{sync_mu};
                writer_entered_critical = release_live_read;
            }
            WriteBinaryFile(live / "a.bin.next", "A1-updated");
            WriteBinaryFile(live / "b.bin.next", "B1-updated");
            fs::remove(live / "a.bin", writer_del_a_ec);
            fs::rename(live / "a.bin.next", live / "a.bin", writer_ren_a_ec);
            fs::remove(live / "b.bin", writer_del_b_ec);
            fs::rename(live / "b.bin.next", live / "b.bin", writer_ren_b_ec);
        }
        {
            std::scoped_lock lk{sync_mu};
            writer_finished = true;
        }
        sync_cv.notify_all();
    });

    const auto captured = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "consistent-v0",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    writer.join();

    CHECK(writer_saw_live_read_still_holding);
    CHECK(writer_entered_critical);
    CHECK(!writer_del_a_ec);
    CHECK(!writer_ren_a_ec);
    CHECK(!writer_del_b_ec);
    CHECK(!writer_ren_b_ec);
    REQUIRE(captured.has_value());
    CHECK(ReadBinaryFile(live / "a.bin") == "A1-updated");
    CHECK(ReadBinaryFile(live / "b.bin") == "B1-updated");

    // Verify captured snapshot has exact consistent pre-write (A0, B0) state with zero tearing.
    const fs::path verify_dir = tmp.root / "verify_v0";
    const auto restored =
        SaveVault::RestoreSnapshot(vault, TestTitleId, TestScope, captured->id, verify_dir);
    REQUIRE(restored.success);
    CHECK(ReadBinaryFile(verify_dir / "a.bin") == "A0");
    CHECK(ReadBinaryFile(verify_dir / "b.bin") == "B0");

#ifdef _WIN32
    // Canonical registry keys: mixed drive/path casing, forward slashes, trailing slashes, and 8.3
    // short paths must resolve to the exact same WriteEpoch instance.
    std::wstring upper_w = live.native();
    std::wstring lower_w = live.native();
    for (wchar_t& ch : upper_w) {
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
    }
    for (wchar_t& ch : lower_w) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch == L'\\') {
            ch = L'/';
        }
    }
    lower_w.push_back(L'/');
    CHECK(SaveVault::GetWriteEpoch(fs::path{upper_w}) ==
          SaveVault::GetWriteEpoch(fs::path{lower_w}));

    std::array<wchar_t, MAX_PATH> short_buf{};
    const DWORD short_len =
        GetShortPathNameW(live.c_str(), short_buf.data(), static_cast<DWORD>(short_buf.size()));
    if (short_len > 0 && short_len < short_buf.size()) {
        CHECK(SaveVault::GetWriteEpoch(fs::path{std::wstring_view{short_buf.data(), short_len}}) ==
              SaveVault::GetWriteEpoch(live));
    }
#endif
}

TEST_CASE("SaveVault retains newly created snapshot on clock rollback and returns nullopt for zero cap",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    for (int i = 1; i <= 16; ++i) {
        WriteBinaryFile(live / "slot.sav", fmt::format("future-{}", i));
        const auto s = SaveVault::CreateSnapshot(
            vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, {},
            SaveVault::SnapshotOptions{.max_unpinned = 16,
                                       .now_ms_override = BaseEpochMs + static_cast<u64>(i) * HourMs});
        REQUIRE(s.has_value());
    }

    // Clock rollback into bucket 16 (older than snapshot 16): new snapshot must still survive.
    WriteBinaryFile(live / "slot.sav", "rolled-back");
    const auto rolled = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "rollback",
        SaveVault::SnapshotOptions{.max_unpinned = 16,
                                   .now_ms_override = BaseEpochMs + 16 * HourMs - 10'000});
    REQUIRE(rolled.has_value());

    const auto listed = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    REQUIRE(listed.size() == 16);
    bool found_rolled = false;
    for (const auto& snap : listed) {
        if (snap.id == rolled->id) {
            found_rolled = true;
        }
    }
    CHECK(found_rolled);

    // Zero cap cannot retain unpinned snapshots, so CreateSnapshot returns nullopt.
    WriteBinaryFile(live / "slot.sav", "zero-cap");
    const auto zero_cap = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, {},
        SaveVault::SnapshotOptions{.max_unpinned = 0,
                                   .now_ms_override = BaseEpochMs + 17 * HourMs});
    CHECK_FALSE(zero_cap.has_value());
}

TEST_CASE("SaveVault stages target before PreRestore, backs up empty live dir, and surfaces recovery/warnings",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "slot.sav", "nonempty");
    const auto nonempty = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "nonempty",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(nonempty.has_value());

    // Empty the live directory and corrupt the target blob: restore must fail without writing PreRestore.
    std::error_code ec;
    fs::remove(live / "slot.sav", ec);
    REQUIRE(!ec);
    const fs::path target_blob =
        SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "blobs" /
        Common::FS::ToU8String(fmt::format("{}.zst", nonempty->files.front().hash));
    std::vector<u8> saved_blob;
    {
        const std::string raw_blob = ReadBinaryFile(target_blob);
        saved_blob.assign(raw_blob.begin(), raw_blob.end());
    }
    WriteBinaryFile(target_blob, "corrupt");

    const auto failed_restore = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, nonempty->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    CHECK_FALSE(failed_restore.success);
    CHECK_FALSE(failed_restore.pre_restore_snapshot.has_value());
    REQUIRE(SaveVault::ListSnapshots(vault, TestTitleId, TestScope).size() == 1);

    // Repair target blob; restore onto existing empty live dir creates PreRestore backup of empty tree.
    WriteBinaryFile(target_blob, std::string_view(reinterpret_cast<const char*>(saved_blob.data()),
                                                  saved_blob.size()));
    WriteBinaryFile(live / "orphan.tmp", "tmp-data");
    const auto ok_restore = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, nonempty->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
    REQUIRE(ok_restore.success);
    REQUIRE(ok_restore.pre_restore_snapshot.has_value());
    CHECK(ok_restore.pre_restore_snapshot->file_count == 0);
    REQUIRE(ok_restore.recovery_dir.has_value());
    CHECK(fs::exists(*ok_restore.recovery_dir / "orphan.tmp"));
    CHECK(ReadBinaryFile(live / "slot.sav") == "nonempty");

    // Restoring the empty PreRestore snapshot returns live back to empty.
    const auto undo_to_empty = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, ok_restore.pre_restore_snapshot->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 3'000});
    REQUIRE(undo_to_empty.success);
    CHECK(ListFilesInDir(live).empty());

    // Exception during post-commit housekeeping must warn without failing a committed restore.
    {
        SaveVault::Detail::SetPostSwapHookForTest(
            [] { throw std::runtime_error("simulated post-commit failure"); });
        SCOPE_EXIT {
            SaveVault::Detail::SetPostSwapHookForTest({});
        };
        const auto warned_restore = SaveVault::RestoreSnapshot(
            vault, TestTitleId, TestScope, nonempty->id, live,
            SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 4'000});
        CHECK(warned_restore.success);
        CHECK_FALSE(warned_restore.warning.empty());
        CHECK(ReadBinaryFile(live / "slot.sav") == "nonempty");
    }
}

TEST_CASE("SaveVault WaitForPendingSnapshots honors bounded timeout", "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";
    WriteBinaryFile(live / "save.bin", "timed-wait");

    SaveVault::Detail::SetWorkerPausedForTest(true);
    {
        SCOPE_EXIT {
            SaveVault::Detail::SetWorkerPausedForTest(false);
        };
        SaveVault::EnqueueAutoSnapshot(
            vault, TestTitleId, TestScope, live,
            SaveVault::SnapshotOptions{.min_auto_interval_ms = 0, .now_ms_override = BaseEpochMs});
        CHECK_FALSE(SaveVault::WaitForPendingSnapshots(std::chrono::milliseconds{20}));
    }
    CHECK(SaveVault::WaitForPendingSnapshots(std::chrono::milliseconds{5'000}));
    CHECK(SaveVault::ListSnapshots(vault, TestTitleId, TestScope).size() == 1);
}

TEST_CASE("SaveVault rejects tampered manifest tree_hash, oversized file entries, and path traversal",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "slot.sav", "v1-data");
    const auto v1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "v1",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(v1.has_value());

    WriteBinaryFile(live / "slot.sav", "v2-live-important");
    const auto v2 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "v2",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(v2.has_value());

    const fs::path scope_dir = SaveVault::ScopeDir(vault, TestTitleId, TestScope);
    const fs::path v1_manifest_path =
        scope_dir / "manifests" / Common::FS::ToU8String(v1->id + ".json");
    const std::string original_json_str = ReadBinaryFile(v1_manifest_path);

    // 1. Forged tree_hash (attempting to match v2's tree_hash so RestoreSnapshot skips PreRestore).
    {
        auto forged = nlohmann::json::parse(original_json_str);
        forged["tree_hash"] = v2->tree_hash;
        WriteBinaryFile(v1_manifest_path, forged.dump(2));

        const auto res = SaveVault::RestoreSnapshot(vault, TestTitleId, TestScope, v1->id, live);
        CHECK_FALSE(res.success);
        CHECK(ReadBinaryFile(live / "slot.sav") == "v2-live-important");
        CHECK_FALSE(
            SaveVault::DiffSnapshotAgainstLive(vault, TestTitleId, TestScope, v1->id, live)
                .has_value());
    }

    // 2. Oversized file size (> 512 MiB) attempting ZSTD OOM allocation.
    {
        auto oversized = nlohmann::json::parse(original_json_str);
        constexpr u64 huge_size = 1024ULL * 1024ULL * 1024ULL; // 1 GiB (> 512 MiB per-file cap)
        oversized["files"][0]["size"] = huge_size;
        oversized["total_bytes"] = huge_size;
        WriteBinaryFile(v1_manifest_path, oversized.dump(2));

        const auto res = SaveVault::RestoreSnapshot(vault, TestTitleId, TestScope, v1->id, live);
        CHECK_FALSE(res.success);
        CHECK(ReadBinaryFile(live / "slot.sav") == "v2-live-important");
    }

    // 3. Mismatched total_bytes / file_count or unsafe empty_dirs traversal.
    {
        auto traversal = nlohmann::json::parse(original_json_str);
        traversal["empty_dirs"] = nlohmann::json::array({"../escape"});
        WriteBinaryFile(v1_manifest_path, traversal.dump(2));

        const auto res = SaveVault::RestoreSnapshot(vault, TestTitleId, TestScope, v1->id, live);
        CHECK_FALSE(res.success);
    }

    // Restore original manifest and confirm valid manifest still restores cleanly.
    WriteBinaryFile(v1_manifest_path, original_json_str);
    WriteBinaryFile(live / "slot.sav", "v3-unbacked-up");
    const auto valid_res = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, v1->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
    REQUIRE(valid_res.success);
    REQUIRE(valid_res.pre_restore_snapshot.has_value());
    CHECK(ReadBinaryFile(live / "slot.sav") == "v1-data");
}

TEST_CASE("SaveVault snapshots and restores empty guest subdirectories while keeping legacy compat",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "slot1/progress.sav", "chapter-3");
    std::error_code ec;
    fs::create_directories(live / "empty_top", ec);
    REQUIRE(!ec);
    fs::create_directories(live / "profiles/slot2/empty_leaf", ec);
    REQUIRE(!ec);

    const auto snap1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "with-empty-dirs",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(snap1.has_value());
    CHECK(snap1->file_count == 1);
    REQUIRE(snap1->empty_dirs.size() == 2);
    CHECK(snap1->empty_dirs[0] == "empty_top");
    CHECK(snap1->empty_dirs[1] == "profiles/slot2/empty_leaf");

    // Mutate directory layout: remove empty_top & profiles, add a different empty dir & new file.
    fs::remove_all(live / "empty_top", ec);
    fs::remove_all(live / "profiles", ec);
    fs::create_directories(live / "later_empty", ec);
    REQUIRE(!ec);

    const auto res = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, snap1->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(res.success);
    REQUIRE(res.pre_restore_snapshot.has_value());
    CHECK(fs::is_directory(live / "empty_top"));
    CHECK(fs::is_directory(live / "profiles/slot2/empty_leaf"));
    CHECK_FALSE(fs::exists(live / "later_empty"));
    CHECK(ReadBinaryFile(live / "slot1/progress.sav") == "chapter-3");

    // Undo restores later_empty and removes empty_top!
    const auto undo = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, res.pre_restore_snapshot->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
    REQUIRE(undo.success);
    CHECK(fs::is_directory(live / "later_empty"));
    CHECK_FALSE(fs::exists(live / "empty_top"));
}

TEST_CASE("SaveVault excludes .yuzu_save_size from snapshots and preserves quota across restore",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    auto write_quota = [](const fs::path& dir, u64 normal_bytes, u64 journal_bytes) {
        std::array<char, 16> raw{};
        for (int i = 0; i < 8; ++i) {
            raw[static_cast<std::size_t>(i)] =
                static_cast<char>((normal_bytes >> (i * 8)) & 0xFFU);
            raw[static_cast<std::size_t>(8 + i)] =
                static_cast<char>((journal_bytes >> (i * 8)) & 0xFFU);
        }
        WriteBinaryFile(dir / ".yuzu_save_size", std::string_view{raw.data(), raw.size()});
    };
    auto read_quota = [](const fs::path& dir) -> std::pair<u64, u64> {
        const std::string raw = ReadBinaryFile(dir / ".yuzu_save_size");
        REQUIRE(raw.size() == 16);
        u64 normal_bytes = 0;
        u64 journal_bytes = 0;
        for (int i = 0; i < 8; ++i) {
            normal_bytes |=
                static_cast<u64>(static_cast<unsigned char>(raw[static_cast<std::size_t>(i)]))
                << (i * 8);
            journal_bytes |=
                static_cast<u64>(static_cast<unsigned char>(raw[static_cast<std::size_t>(8 + i)]))
                << (i * 8);
        }
        return {normal_bytes, journal_bytes};
    };

    write_quota(live, 0x100000ULL, 0x40000ULL);
    WriteBinaryFile(live / "game.sav", "0123456789ABCDEF"); // 16 bytes

    const auto snap = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "quota-test",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(snap.has_value());
    CHECK(snap->file_count == 1);
    CHECK(snap->total_bytes == 16);
    CHECK(snap->files.front().rel_path == "game.sav");

    // Shrink live quota below 16 bytes (e.g. 4 bytes) and mutate save; restore must bump normal
    // quota to >= 16 while preserving journal quota and NOT flagging .yuzu_save_size as recovery.
    write_quota(live, 4ULL, 0x40000ULL);
    WriteBinaryFile(live / "game.sav", "tiny");
    const auto res_bump = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, snap->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(res_bump.success);
    CHECK_FALSE(res_bump.recovery_dir.has_value());
    REQUIRE(fs::exists(live / ".yuzu_save_size"));
    const auto [bumped_normal, bumped_journal] = read_quota(live);
    CHECK(bumped_normal == 16ULL);
    CHECK(bumped_journal == 0x40000ULL);

    // Larger existing quota (0x200000) is preserved untouched across restore.
    write_quota(live, 0x200000ULL, 0x80000ULL);
    WriteBinaryFile(live / "game.sav", "changed-again");
    const auto res_keep = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, snap->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
    REQUIRE(res_keep.success);
    const auto [kept_normal, kept_journal] = read_quota(live);
    CHECK(kept_normal == 0x200000ULL);
    CHECK(kept_journal == 0x80000ULL);
}

TEST_CASE("SaveVault cleans stale sibling .lichii_save_journal entries on restore while preserving .no_journal",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path parent = tmp.root / "nand_user_save";
    const fs::path live = parent / "01007EF00011E000";
    const fs::path journal = parent / ".lichii_save_journal";

    WriteBinaryFile(live / "slot.sav", "clean-state");
    const auto snap = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "clean",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(snap.has_value());

    WriteBinaryFile(live / "slot.sav", "dirty-live-state");
    WriteBinaryFile(journal / "01007EF00011E000.committing", "1");
    WriteBinaryFile(journal / "01007EF00011E000.prev" / "slot.sav", "stale-prev");
    WriteBinaryFile(journal / "01007EF00011E000.work" / "slot.sav", "stale-work");
    WriteBinaryFile(journal / "01007EF00011E000.stage_tmp" / "slot.sav", "stale-stage");
    WriteBinaryFile(journal / "01007EF00011E000.prev_sync_pending", "1");
    WriteBinaryFile(journal / "01007EF00011E000.no_journal", "keep");
    WriteBinaryFile(journal / "0100000000010000.committing", "other-title-keep");

    const auto res = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, snap->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(res.success);
    CHECK(ReadBinaryFile(live / "slot.sav") == "clean-state");

    CHECK_FALSE(fs::exists(journal / "01007EF00011E000.committing"));
    CHECK_FALSE(fs::exists(journal / "01007EF00011E000.prev"));
    CHECK_FALSE(fs::exists(journal / "01007EF00011E000.work"));
    CHECK_FALSE(fs::exists(journal / "01007EF00011E000.stage_tmp"));
    CHECK_FALSE(fs::exists(journal / "01007EF00011E000.prev_sync_pending"));
    CHECK(fs::exists(journal / "01007EF00011E000.no_journal"));
    CHECK(fs::exists(journal / "0100000000010000.committing"));
}

TEST_CASE("SaveVault allows incompressible ZSTD frame overhead up to ZSTD_compressBound at raw size cap",
          "[common][save_vault]") {
    constexpr u64 prod_raw_cap = 512ULL * 1024ULL * 1024ULL;
    const u64 prod_compressed_cap = SaveVault::Detail::MaxCompressedBlobBytesForTest(prod_raw_cap);
    CHECK(prod_compressed_cap > prod_raw_cap);
    CHECK(prod_compressed_cap >= SaveVault::Detail::ZstdCompressBoundForTest(prod_raw_cap));

    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    constexpr u64 test_raw_cap = 65536ULL;
    SaveVault::Detail::SetMaxSnapshotFileBytesForTest(test_raw_cap);
    SCOPE_EXIT {
        SaveVault::Detail::SetMaxSnapshotFileBytesForTest(std::nullopt);
    };

    std::string high_entropy(static_cast<std::size_t>(test_raw_cap), '\0');
    u64 prng = 0xD1B54A32D192ED03ULL;
    for (std::size_t i = 0; i < high_entropy.size(); ++i) {
        prng ^= prng >> 12;
        prng ^= prng << 25;
        prng ^= prng >> 27;
        const u64 mixed = prng * 0x2545F4914F6CDD1DULL;
        high_entropy[i] = static_cast<char>((mixed >> 56) & 0xFFU);
    }

    WriteBinaryFile(live / "entropy.sav", high_entropy);
    const auto snap = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "entropy-exact-cap",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(snap.has_value());
    REQUIRE(snap->files.size() == 1);
    CHECK(snap->total_bytes == test_raw_cap);

    const fs::path blob_path =
        SaveVault::ScopeDir(vault, TestTitleId, TestScope) / "blobs" /
        Common::FS::ToU8String(fmt::format("{}.zst", snap->files.front().hash));
    std::error_code sz_ec;
    const u64 on_disk_zst_bytes = static_cast<u64>(fs::file_size(blob_path, sz_ec));
    REQUIRE(!sz_ec);
    // Incompressible payload at exact raw cap produces a .zst frame strictly larger than raw cap.
    CHECK(on_disk_zst_bytes > test_raw_cap);
    CHECK(on_disk_zst_bytes <= SaveVault::Detail::MaxCompressedBlobBytesForTest(test_raw_cap));

    // Auto-commit dedup re-verifies existing blobs via SnapshotBlobsUsable -> VerifyBlob.
    const auto dedup = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::AutoCommit, {},
        SaveVault::SnapshotOptions{.min_auto_interval_ms = 0,
                                   .now_ms_override = BaseEpochMs + 1'000});
    CHECK_FALSE(dedup.has_value());

    // Mutate live file and verify RestoreSnapshot decompresses the >raw_cap .zst blob cleanly.
    WriteBinaryFile(live / "entropy.sav", "overwritten");
    const auto restored = SaveVault::RestoreSnapshot(
        vault, TestTitleId, TestScope, snap->id, live,
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
    REQUIRE(restored.success);
    CHECK(ReadBinaryFile(live / "entropy.sav") == high_entropy);

    // Raw file strictly exceeding raw_cap (test_raw_cap + 1) is still rejected.
    std::string over_cap = high_entropy;
    over_cap.push_back('X');
    WriteBinaryFile(live / "entropy.sav", over_cap);
    const auto rejected = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "over-cap",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 3'000});
    CHECK_FALSE(rejected.has_value());
}

TEST_CASE("SaveVault rejects oversized serialized manifests before write and rolls back on post-swap directory sync failure",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path parent = tmp.root / "save_parent";
    const fs::path live = parent / "01007EF00011E000";

    WriteBinaryFile(live / "slot.sav", "v1-clean");
    {
        SaveVault::Detail::SetMaxManifestFileBytesForTest(1024ULL);
        SCOPE_EXIT {
            SaveVault::Detail::SetMaxManifestFileBytesForTest(std::nullopt);
        };

        const auto v1 = SaveVault::CreateSnapshot(
            vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "short",
            SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
        REQUIRE(v1.has_value());

        const std::string huge_label(2048, 'L');
        WriteBinaryFile(live / "slot.sav", "v2-unwritten");
        const auto too_big_create = SaveVault::CreateSnapshot(
            vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, huge_label,
            SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
        CHECK_FALSE(too_big_create.has_value());
        REQUIRE(SaveVault::ListSnapshots(vault, TestTitleId, TestScope).size() == 1);

        // SetSnapshotPinnedAndLabel must reject oversized output BEFORE overwriting valid v1.
        CHECK_FALSE(SaveVault::SetSnapshotPinnedAndLabel(vault, TestTitleId, TestScope, v1->id,
                                                         true, huge_label));
        const auto after_failed_rename = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
        REQUIRE(after_failed_rename.size() == 1);
        CHECK(after_failed_rename.front().id == v1->id);
        CHECK_FALSE(after_failed_rename.front().pinned);
        CHECK(after_failed_rename.front().label == "short");
    }

    const auto listed = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    REQUIRE(listed.size() == 1);
    const std::string v1_id = listed.front().id;

    // 1. PreRestore manifest sync failure aborts before touching live save directory.
    WriteBinaryFile(live / "slot.sav", "v2-important-live");
    {
        std::atomic<int> manifests_syncs{0};
        SaveVault::Detail::SetSyncDirectoryHookForTest(
            [&manifests_syncs](const fs::path& dir_path) {
                if (dir_path.filename() == "manifests") {
                    // First sync happens inside WriteStringAtomic for PreRestore; second sync
                    // happens during explicit PreRestore verification before swap.
                    if (manifests_syncs.fetch_add(1, std::memory_order_acq_rel) >= 1) {
                        return false;
                    }
                }
                return true;
            });
        SCOPE_EXIT {
            SaveVault::Detail::SetSyncDirectoryHookForTest({});
        };

        const auto aborted = SaveVault::RestoreSnapshot(
            vault, TestTitleId, TestScope, v1_id, live,
            SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
        CHECK_FALSE(aborted.success);
        CHECK_FALSE(aborted.pre_restore_snapshot.has_value());
        CHECK(ReadBinaryFile(live / "slot.sav") == "v2-important-live");
    }

    // 2. Post-swap parent_dir sync failure rolls back live save without discarding prev_dir data.
    {
        std::atomic<bool> failed_once{false};
        SaveVault::Detail::SetSyncDirectoryHookForTest(
            [&parent, &failed_once](const fs::path& dir_path) {
                std::error_code eq_ec;
                if (fs::equivalent(dir_path, parent, eq_ec) && !eq_ec) {
                    // Fail specifically when .vault_restore_prev_* exists in parent (right after
                    // swap renames, before deleting prev_dir).
                    std::error_code iter_ec;
                    for (fs::directory_iterator it(parent, iter_ec), end;
                         it != end && !iter_ec; it.increment(iter_ec)) {
                        const std::string fname =
                            Common::FS::PathToUTF8String(it->path().filename());
                        if (fname.starts_with(".vault_restore_prev_") &&
                            !failed_once.exchange(true, std::memory_order_acq_rel)) {
                            return false;
                        }
                    }
                }
                return true;
            });
        SCOPE_EXIT {
            SaveVault::Detail::SetSyncDirectoryHookForTest({});
        };

        const auto rolled_back = SaveVault::RestoreSnapshot(
            vault, TestTitleId, TestScope, v1_id, live,
            SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 3'000});
        CHECK(failed_once.load(std::memory_order_acquire));
        CHECK_FALSE(rolled_back.success);
        CHECK(ReadBinaryFile(live / "slot.sav") == "v2-important-live");
    }
}

TEST_CASE("SaveVault ResolveVaultTitleIdFromSaveDir aligns secondary program T+1 with base title T",
          "[common][save_vault]") {
    constexpr u64 base_title = 0x01007EF00011E000ULL;
    constexpr u64 secondary_program = base_title + 1ULL;
    constexpr u64 fallback_id = 0x0100AAA000BBB000ULL;

    const fs::path legacy_account =
        fs::path{"nand/user/save/0000000000000000/00112233445566778899AABBCCDDEEFF/01007EF00011E000"};
    const fs::path legacy_trailing =
        fs::path{"nand/user/save/0000000000000000/00112233445566778899AABBCCDDEEFF/01007ef00011e000/"};
    const fs::path future_account = fs::path{
        "nand/user/save/account/00112233445566778899AABBCCDDEEFF/01007EF00011E000/0"};
    const fs::path future_device = fs::path{"nand/user/save/device/01007EF00011E000/0"};
    const fs::path system_save =
        fs::path{"nand/system/save/8000000000000010/00112233445566778899AABBCCDDEEFF"};
    const fs::path zero_leaf = fs::path{"nand/user/save/0000000000000000"};
    const fs::path non_hex = fs::path{"nand/user/save/custom_live"};

    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(legacy_account, secondary_program) ==
          base_title);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(legacy_account, base_title) == base_title);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(legacy_trailing, secondary_program) ==
          base_title);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(future_account, secondary_program) ==
          base_title);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(future_device, secondary_program) ==
          base_title);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(system_save, fallback_id) == fallback_id);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(zero_leaf, fallback_id) == fallback_id);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir(non_hex, fallback_id) == fallback_id);
    CHECK(SaveVault::ResolveVaultTitleIdFromSaveDir({}, fallback_id) == fallback_id);

    // End-to-end: auto-snapshot enqueued by T+1 is listed and restorable under T's dialog query.
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path shared_account_dir =
        tmp.root / "user/save/0000000000000000/00112233445566778899AABBCCDDEEFF/01007EF00011E000";
    WriteBinaryFile(shared_account_dir / "main.sav", "written-by-subprogram");

    const u64 hook_title_id =
        SaveVault::ResolveVaultTitleIdFromSaveDir(shared_account_dir, secondary_program);
    const u64 dialog_title_id =
        SaveVault::ResolveVaultTitleIdFromSaveDir(shared_account_dir, base_title);
    REQUIRE(hook_title_id == base_title);
    REQUIRE(dialog_title_id == base_title);

    SaveVault::EnqueueAutoSnapshot(
        vault, hook_title_id, TestScope, shared_account_dir,
        SaveVault::SnapshotOptions{.min_auto_interval_ms = 0, .now_ms_override = BaseEpochMs});
    REQUIRE(SaveVault::WaitForPendingSnapshots(std::chrono::milliseconds{5'000}));

    const auto visible_in_base_dialog =
        SaveVault::ListSnapshots(vault, dialog_title_id, TestScope);
    REQUIRE(visible_in_base_dialog.size() == 1);
    CHECK(visible_in_base_dialog.front().total_bytes == 21);
}

TEST_CASE("SaveVault DiffSnapshotsAgainstLive and CaptureLiveSaveSummary scan live directory once",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "a.sav", "alpha");
    WriteBinaryFile(live / "b.sav", "bravo");
    const auto s1 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "s1",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(s1.has_value());

    WriteBinaryFile(live / "b.sav", "bravo-v2");
    WriteBinaryFile(live / "c.sav", "charlie");
    const auto s2 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "s2",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
    REQUIRE(s2.has_value());

    std::error_code rm_ec;
    fs::remove(live / "a.sav", rm_ec);
    REQUIRE(!rm_ec);
    WriteBinaryFile(live / "d.sav", "delta-extended");
    const auto s3 = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "s3",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 2'000});
    REQUIRE(s3.has_value());

    // Mutate live state once more so all 3 snapshots have distinct diffs.
    WriteBinaryFile(live / "e.sav", "echo");

    std::atomic<int> live_capture_count{0};
    SaveVault::Detail::SetLiveReadHookForTest(
        [&live_capture_count] { live_capture_count.fetch_add(1, std::memory_order_acq_rel); });
    SCOPE_EXIT {
        SaveVault::Detail::SetLiveReadHookForTest({});
    };

    const auto batch_diffs =
        SaveVault::DiffSnapshotsAgainstLive(vault, TestTitleId, TestScope, live);
    CHECK(live_capture_count.load(std::memory_order_acquire) == 1);
    REQUIRE(batch_diffs.size() == 3);

    // Reusable LiveSaveSummary performs one capture and zero extra captures on pin/rename diffs.
    const auto cached_live = SaveVault::CaptureLiveSaveSummary(live);
    REQUIRE(cached_live.has_value());
    CHECK(cached_live->exists);
    CHECK(cached_live->file_count == 4);
    CHECK(live_capture_count.load(std::memory_order_acquire) == 2);

    REQUIRE(SaveVault::SetSnapshotPinnedAndLabel(vault, TestTitleId, TestScope, s1->id, true,
                                                 "pinned-s1"));
    const auto refreshed_list = SaveVault::ListSnapshots(vault, TestTitleId, TestScope);
    REQUIRE(refreshed_list.size() == 3);
    for (const auto& snap : refreshed_list) {
        const auto from_cached = SaveVault::DiffSnapshotAgainstLiveSummary(snap, *cached_live);
        const auto from_batch = batch_diffs.at(snap.id);
        CHECK(from_cached.added == from_batch.added);
        CHECK(from_cached.modified == from_batch.modified);
        CHECK(from_cached.removed == from_batch.removed);
        CHECK(from_cached.bytes_delta == from_batch.bytes_delta);
        CHECK(from_cached.bytes_delta_abs == from_batch.bytes_delta_abs);
        CHECK(from_cached.bytes_delta_negative == from_batch.bytes_delta_negative);
    }
    // Zero extra live captures occurred during metadata update + cached diffing.
    CHECK(live_capture_count.load(std::memory_order_acquire) == 2);

    // Cross-check batch results against single-snapshot DiffSnapshotAgainstLive.
    SaveVault::Detail::SetLiveReadHookForTest({});
    for (const auto& snap : refreshed_list) {
        const auto single =
            SaveVault::DiffSnapshotAgainstLive(vault, TestTitleId, TestScope, snap.id, live);
        REQUIRE(single.has_value());
        const auto& batched = batch_diffs.at(snap.id);
        CHECK(batched.added == single->added);
        CHECK(batched.modified == single->modified);
        CHECK(batched.removed == single->removed);
        CHECK(batched.bytes_delta == single->bytes_delta);
    }
}

TEST_CASE("Service::FileSystem::IFile serializes Read, GetSize, and destructor flushes with WriteEpoch",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path live = tmp.root / "live_fsp";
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

    Service::FileSystem::IFileSystem fsp_fs{system, vfs_dir, {}, true, {}, epoch};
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

    // 2. Opening a writable handle causes BOTH early_ro_file (opened before rw_file!) and
    //    shared_ro (opened after rw_file!) plus rw_file itself to serialize Read, GetSize,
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
            CHECK(rw_file->Read(FileSys::ReadOption::None, &read_bytes, 0,
                                std::span<u8>{read_buf},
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
    // Even while early_ro_file still keeps RealVfsFile open, SaveVault captures the "WXYZ" bytes
    // flushed by rw_file's ~IFile() under ScopedWriteEpoch.
    const auto captured_while_ro_open = SaveVault::CreateSnapshot(
        tmp.root / "vault_fsp", TestTitleId, TestScope, live, SaveVault::Trigger::Manual);
    REQUIRE(captured_while_ro_open.has_value());
    CHECK(captured_while_ro_open->total_bytes == 4);
    early_ro_file.reset();
    CHECK(ReadBinaryFile(live / "state.sav") == "WXYZ");
}
