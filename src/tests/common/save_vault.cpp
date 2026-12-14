// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/file.h"
#include "common/fs/fs_types.h"
#include "common/fs/fs_util.h"
#include "common/save_vault.h"
#include "common/scope_exit.h"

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

    // Empty dir (or containing only ignored journal/tmp files) is skipped on AutoCommit.
    fs::create_directories(live);
    WriteBinaryFile(live / ".lichii_save_journal", "journal-state");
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

TEST_CASE("SaveVault rejects captures overlapping live mutations or tree drift",
          "[common][save_vault]") {
    TempDirGuard tmp;
    const fs::path vault = tmp.root / "vault";
    const fs::path live = tmp.root / "live";

    WriteBinaryFile(live / "a.bin", "A0");
    WriteBinaryFile(live / "b.bin", "B0");
    const auto base = SaveVault::CreateSnapshot(
        vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "base",
        SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs});
    REQUIRE(base.has_value());

    // Simulate a concurrent mutation between Pass 1 (cached A0) and Pass 2 verification.
    {
        bool hook_ran = false;
        SaveVault::Detail::SetPreVerifyHookForTest([&] {
            hook_ran = true;
            WriteBinaryFile(live / "a.bin", "A1");
            WriteBinaryFile(live / "b.bin", "B1");
        });
        SCOPE_EXIT {
            SaveVault::Detail::SetPreVerifyHookForTest({});
        };
        const auto torn = SaveVault::CreateSnapshot(
            vault, TestTitleId, TestScope, live, SaveVault::Trigger::Manual, "torn",
            SaveVault::SnapshotOptions{.now_ms_override = BaseEpochMs + 1'000});
        CHECK(hook_ran);
        CHECK_FALSE(torn.has_value());
    }
    REQUIRE(SaveVault::ListSnapshots(vault, TestTitleId, TestScope).size() == 1);

    // Active WriteEpoch overlap also rejects capture even if files end up identical (ABA).
    {
        const SaveVault::ScopedWriteEpoch active_write{SaveVault::GetWriteEpoch(live)};
        const auto overlapped = SaveVault::CreateSnapshot(
            vault, TestTitleId, TestScope, live, SaveVault::Trigger::AutoCommit, {},
            SaveVault::SnapshotOptions{.min_auto_interval_ms = 0,
                                       .now_ms_override = BaseEpochMs + 2'000});
        CHECK_FALSE(overlapped.has_value());
    }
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
