// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <fstream>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/display_hdr.h"
#include "tests/common/temp_dir.h"

using Common::DisplayHdrCapability;
using Common::DisplayHdrInfo;
using Common::DisplayHdrSwitchBackend;
using Common::DisplayHdrTarget;
using Common::HdrRestoreMarkerStatus;
using Common::HdrRestoreRecord;
using Common::ResolveHdrOutput;
using Common::WindowsHdrSwitchController;
using Settings::HdrMode;

TEST_CASE("HDR Auto follows the monitor's HDR state", "[display_hdr]") {
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const DisplayHdrInfo sdr{
        .hdr_enabled = false, .max_luminance = 270.0f, .sdr_white_level = 80.0f};
    REQUIRE(ResolveHdrOutput(hdr, HdrMode::Auto, 0, 0).enabled);
    REQUIRE_FALSE(ResolveHdrOutput(sdr, HdrMode::Auto, 0, 0).enabled);
    // A host that cannot tell gets SDR.
    REQUIRE_FALSE(ResolveHdrOutput(std::nullopt, HdrMode::Auto, 0, 0).enabled);
}

TEST_CASE("HDR On and Off ignore the monitor", "[display_hdr]") {
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const DisplayHdrInfo sdr{
        .hdr_enabled = false, .max_luminance = 270.0f, .sdr_white_level = 80.0f};
    REQUIRE(ResolveHdrOutput(sdr, HdrMode::On, 0, 0).enabled);
    REQUIRE(ResolveHdrOutput(std::nullopt, HdrMode::On, 0, 0).enabled);
    REQUIRE_FALSE(ResolveHdrOutput(hdr, HdrMode::Off, 0, 0).enabled);
    REQUIRE_FALSE(ResolveHdrOutput(std::nullopt, HdrMode::Off, 0, 0).enabled);
}

TEST_CASE("HDR luminance of 0 follows the monitor", "[display_hdr]") {
    const DisplayHdrInfo display{
        .hdr_enabled = true, .max_luminance = 1000.4f, .sdr_white_level = 240.0f};
    const auto output = ResolveHdrOutput(display, HdrMode::Auto, 0, 0);
    REQUIRE(output.peak_luminance == 1000);
    REQUIRE(output.reference_white == 240);
}

TEST_CASE("HDR luminance settings override the monitor", "[display_hdr]") {
    const DisplayHdrInfo display{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const auto output = ResolveHdrOutput(display, HdrMode::Auto, 600, 900);
    REQUIRE(output.peak_luminance == 600);
    REQUIRE(output.reference_white == 600); // capped at peak
}

TEST_CASE("HDR luminance without a monitor uses the Switch 2 calibration", "[display_hdr]") {
    const auto output = ResolveHdrOutput(std::nullopt, HdrMode::Auto, 0, 0);
    REQUIRE(output.peak_luminance == 300);
    REQUIRE(output.reference_white == 200);
    REQUIRE(ResolveHdrOutput(std::nullopt, HdrMode::Auto, 30, 0).peak_luminance == 80);
    REQUIRE(ResolveHdrOutput(std::nullopt, HdrMode::Auto, 1000, 0).reference_white == 300);
}

TEST_CASE("The HDR monitor counts only real changes and target moves", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    REQUIRE_FALSE(monitor.Current().has_value());
    REQUIRE(monitor.Generation() == 0);
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const Common::DisplayHdrTarget mon_a{1U, 0, 10U, R"(\\?\DISPLAY#A)"};
    const Common::DisplayHdrTarget mon_b{1U, 0, 20U, R"(\\?\DISPLAY#B)"};
    REQUIRE(monitor.Update(hdr, mon_a));
    REQUIRE(monitor.Generation() == 1);
    REQUIRE_FALSE(monitor.Update(hdr, mon_a)); // same info & target
    REQUIRE(monitor.Generation() == 1);
    // Moving between two identically-calibrated HDR monitors still bumps generation.
    REQUIRE(monitor.Update(hdr, mon_b));
    REQUIRE(monitor.Generation() == 2);
    // Stale watcher sample taken before generation changed is discarded.
    REQUIRE_FALSE(monitor.UpdateIfUnchanged(1, std::nullopt, std::nullopt));
    REQUIRE(monitor.Generation() == 2);
    REQUIRE(monitor.Current() == hdr);
    // Matching generation accepts the update.
    REQUIRE(monitor.UpdateIfUnchanged(2, std::nullopt, std::nullopt));
    REQUIRE(monitor.Generation() == 3);
    REQUIRE_FALSE(monitor.Current().has_value());
}

TEST_CASE("HDR Auto switches with the monitor's reading", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    monitor.Update(
        DisplayHdrInfo{.hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f});
    REQUIRE(ResolveHdrOutput(monitor.Current(), HdrMode::Auto, 0, 0).enabled);
    monitor.Update(
        DisplayHdrInfo{.hdr_enabled = false, .max_luminance = 1000.0f, .sdr_white_level = 240.0f});
    REQUIRE_FALSE(ResolveHdrOutput(monitor.Current(), HdrMode::Auto, 0, 0).enabled);
}

TEST_CASE("The guest is told HDR only while the swapchain presents HDR", "[display_hdr]") {
    using Common::ResolveGuestHdrOutput;
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    const DisplayHdrInfo sdr{
        .hdr_enabled = false, .max_luminance = 270.0f, .sdr_white_level = 80.0f};
    REQUIRE(ResolveGuestHdrOutput(hdr, HdrMode::Auto, 0, 0, true).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(hdr, HdrMode::Auto, 0, 0, false).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(sdr, HdrMode::Auto, 0, 0, true).enabled);
    REQUIRE(ResolveGuestHdrOutput(sdr, HdrMode::On, 0, 0, true).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(sdr, HdrMode::On, 0, 0, false).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(hdr, HdrMode::Off, 0, 0, true).enabled);
    const auto sdr_answer = ResolveGuestHdrOutput(hdr, HdrMode::Auto, 0, 0, false);
    REQUIRE(sdr_answer.peak_luminance == 1000);
    REQUIRE(sdr_answer.reference_white == 240);
}

TEST_CASE("A swapchain HDR change counts as a display change", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    REQUIRE_FALSE(monitor.PresentingHdr());
    monitor.SetPresentingHdr(false);
    REQUIRE(monitor.Generation() == 0);
    monitor.SetPresentingHdr(true);
    REQUIRE(monitor.PresentingHdr());
    REQUIRE(monitor.Generation() == 1);
    monitor.SetPresentingHdr(true);
    REQUIRE(monitor.Generation() == 1);
    monitor.SetPresentingHdr(false);
    REQUIRE(monitor.Generation() == 2);
}

TEST_CASE("Windows auto-HDR switches SDR-capable monitors on, releases mid-session on Off, and "
          "handles failed releases safely",
          "[display_hdr]") {
    using Common::DisplayHdrCapability;
    using Common::DisplayHdrSwitchBackend;
    using Common::DisplayHdrTarget;
    using Common::WindowsHdrSwitchController;

    const Tests::TempDir temp_dir{"hdr_restore_basic"};
    const auto marker = temp_dir / "marker.txt";

    const DisplayHdrTarget monitor_a{0x1234U, 0, 4352U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_b{0x1234U, 0, 8704U, R"(\\?\DISPLAY#MON_B)"};
    void* const win_a = reinterpret_cast<void*>(1);
    void* const win_b = reinterpret_cast<void*>(2);
    bool hdr_a = false;
    bool hdr_b = false;
    bool fail_next_set = false;
    std::vector<std::pair<DisplayHdrTarget, bool>> calls;

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void* w) -> std::optional<DisplayHdrTarget> {
            return w == win_b ? monitor_b : monitor_a;
        },
        .enumerate_targets = {},
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true,
                                        .hdr_enabled = (t == monitor_b) ? hdr_b : hdr_a};
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            calls.emplace_back(t, enable);
            if (fail_next_set) {
                return false;
            }
            if (t == monitor_b) {
                hdr_b = enable;
            } else {
                hdr_a = enable;
            }
            return true;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {4242U, 999999U}; },
        .is_process_alive = {},
    };

    // Unwritable / empty marker path refuses HDR switch before touching OS state.
    WindowsHdrSwitchController controller{backend};
    CHECK_FALSE(controller.Acquire(win_a, HdrMode::Auto, true, {}));
    CHECK(calls.empty());
    CHECK_FALSE(hdr_a);

    // Normal acquire writes crash-safe marker and switches monitor A on.
    REQUIRE(controller.Acquire(win_a, HdrMode::Auto, true, marker));
    CHECK(hdr_a);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_a});
    const auto rec = Common::ReadHdrRestoreMarker(marker);
    REQUIRE(rec.has_value());
    CHECK(rec->target == monitor_a);
    CHECK(rec->owner_pid == 4242U);
    CHECK(rec->owner_start_time == 999999U);

    // Failed SDR release during monitor A->B handoff retains A and aborts B.
    fail_next_set = true;
    CHECK_FALSE(controller.Acquire(win_b, HdrMode::Auto, true, marker));
    CHECK(hdr_a);
    CHECK_FALSE(hdr_b);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_a});
    CHECK(Common::ReadHdrRestoreMarker(marker).has_value());

    // Failed release on teardown keeps marker and target retryable; succeeding later cleans up.
    CHECK_FALSE(controller.Release());
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_a});
    CHECK(Common::ReadHdrRestoreMarker(marker).has_value());

    fail_next_set = false;
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_a);
    CHECK_FALSE(controller.ActiveTarget().has_value());
    CHECK_FALSE(Common::ReadHdrRestoreMarker(marker).has_value());
    CHECK_FALSE(controller.Release());

    // Mid-session switch to HdrMode::Off or auto_switch=false releases owned target.
    REQUIRE(controller.Acquire(win_a, HdrMode::On, true, marker));
    CHECK(hdr_a);
    CHECK_FALSE(controller.Acquire(win_a, HdrMode::Off, true, marker));
    CHECK_FALSE(hdr_a);
    CHECK_FALSE(controller.ActiveTarget().has_value());
}

TEST_CASE("Windows auto-HDR recovers across reboot LUID changes, respects live owners, and retries "
          "failures",
          "[display_hdr]") {
    using Common::DisplayHdrCapability;
    using Common::DisplayHdrSwitchBackend;
    using Common::DisplayHdrTarget;
    using Common::HdrRestoreMarkerStatus;
    using Common::WindowsHdrSwitchController;

    const Tests::TempDir temp_dir{"hdr_restore_reboot"};
    const auto marker = temp_dir / "marker.txt";

    // Saved with old LUID 0x1111 + target 10; after reboot monitor_a moved to LUID 0x9999 + target 77.
    const DisplayHdrTarget saved_a{0x1111U, 0, 10U, R"(\\?\DISPLAY#REBOOT_A)"};
    const DisplayHdrTarget rebooted_a{0x9999U, 2, 77U, R"(\\?\DISPLAY#REBOOT_A)"};
    const DisplayHdrTarget decoy_old_tuple{0x1111U, 0, 10U, R"(\\?\DISPLAY#OTHER)"};

    bool owner_alive = true;
    bool monitor_connected = true;
    bool allow_restore = true;
    int set_calls = 0;
    bool hdr_rebooted_a = true;
    bool hdr_decoy = true;

    REQUIRE(Common::WriteHdrRestoreMarker(
        marker, HdrRestoreRecord{.target = saved_a, .owner_pid = 8080U, .owner_start_time = 12345U}));

    DisplayHdrSwitchBackend backend{
        .resolve_target = {},
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> {
            if (!monitor_connected) {
                return {decoy_old_tuple};
            }
            return {decoy_old_tuple, rebooted_a};
        },
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            if (t == rebooted_a) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_rebooted_a};
            }
            if (t == decoy_old_tuple) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_decoy};
            }
            return std::nullopt;
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            ++set_calls;
            if (!allow_restore) {
                return false;
            }
            if (t == rebooted_a) {
                hdr_rebooted_a = enable;
                return true;
            }
            if (t == decoy_old_tuple) {
                hdr_decoy = enable;
                return true;
            }
            return false;
        },
        .current_process_identity = {},
        .is_process_alive = [&](u64 pid, u64 start) {
            return owner_alive && pid == 8080U && start == 12345U;
        },
    };

    // Live instance owns marker (monitor connected, setter allowed): recovery must NOT call set_state.
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK(set_calls == 0);
    CHECK(hdr_rebooted_a);
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status == HdrRestoreMarkerStatus::Valid);

    // Owner dead, monitor_a disconnected, setter allowed: decoy matching old LUID must NOT be called.
    owner_alive = false;
    monitor_connected = false;
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK(set_calls == 0);
    CHECK(hdr_decoy);
    CHECK(hdr_rebooted_a);
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status == HdrRestoreMarkerStatus::Valid);

    // Monitor reconnected under new LUID, first disable fails -> marker preserved for retry.
    monitor_connected = true;
    allow_restore = false;
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK(set_calls == 1);
    CHECK(hdr_rebooted_a);
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status == HdrRestoreMarkerStatus::Valid);

    // Disable succeeds -> rebooted monitor_a restored to SDR, decoy untouched, marker invalidated.
    allow_restore = true;
    REQUIRE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK_FALSE(hdr_rebooted_a);
    CHECK(hdr_decoy);
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status ==
          HdrRestoreMarkerStatus::MissingOrCompleted);
    Common::InvalidateAndRemoveHdrRestoreMarker(marker);
}

TEST_CASE("Pending HDR restore marker blocks overwrite on second acquire and IoError preserves state",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_restore_pending"};
    const std::filesystem::path marker = temp_dir / "marker.txt";

    const DisplayHdrTarget monitor_a{0x1234U, 0, 4352U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_b{0x1234U, 0, 8704U, R"(\\?\DISPLAY#MON_B)"};
    bool hdr_b = false;
    int set_calls = 0;

    REQUIRE(Common::WriteHdrRestoreMarker(
        marker, HdrRestoreRecord{.target = monitor_a, .owner_pid = 1111U, .owner_start_time = 2222U}));

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> { return monitor_b; },
        .enumerate_targets = {},
        .query_state = [&](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_b};
        },
        .set_state = [&](const DisplayHdrTarget&, bool enable) {
            ++set_calls;
            hdr_b = enable;
            return true;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {3333U, 4444U}; },
        .is_process_alive = {},
    };

    WindowsHdrSwitchController controller{backend};
    CHECK_FALSE(controller.Acquire(reinterpret_cast<void*>(2), HdrMode::Auto, true, marker));
    CHECK(set_calls == 0);
    CHECK_FALSE(hdr_b);
    const auto preserved = Common::ReadHdrRestoreMarker(marker);
    REQUIRE(preserved.has_value());
    CHECK(preserved->target == monitor_a);

    REQUIRE(Common::InvalidateAndRemoveHdrRestoreMarker(marker));
    REQUIRE(controller.Acquire(reinterpret_cast<void*>(2), HdrMode::Auto, true, marker));
    CHECK(hdr_b);
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_b);

    // A directory path cannot be read as a regular marker file -> IoError, and recovery leaves it alone.
    const std::filesystem::path dir_marker = temp_dir / "dir_marker";
    std::filesystem::create_directories(dir_marker);
    CHECK(Common::ReadHdrRestoreMarkerState(dir_marker).status == HdrRestoreMarkerStatus::IoError);
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(dir_marker, backend));
    CHECK(std::filesystem::is_directory(dir_marker));
    std::filesystem::remove(dir_marker);

    // If ReleaseLocked restores SDR then fails marker cleanup (IoError), a subsequent same-target
    // Acquire must finish pending cleanup and re-enable HDR instead of returning a stale true.
    REQUIRE(controller.Acquire(reinterpret_cast<void*>(2), HdrMode::Auto, true, marker));
    CHECK(hdr_b);
    REQUIRE(Common::InvalidateAndRemoveHdrRestoreMarker(marker));
    std::filesystem::create_directories(marker);

    const int calls_before_release = set_calls;
    CHECK_FALSE(controller.Release());
    CHECK_FALSE(hdr_b);
    CHECK(set_calls == calls_before_release + 1);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_b});

    // While cleanup still fails, same-target Acquire does not report HDR enabled or toggle SDR again.
    CHECK_FALSE(controller.Acquire(reinterpret_cast<void*>(2), HdrMode::Auto, true, marker));
    CHECK_FALSE(hdr_b);
    CHECK(set_calls == calls_before_release + 1);

    // Once marker path recovers, same-target Acquire finishes release cleanup and re-enables HDR.
    std::filesystem::remove(marker);
    REQUIRE(controller.Acquire(reinterpret_cast<void*>(2), HdrMode::Auto, true, marker));
    CHECK(hdr_b);
    CHECK(set_calls == calls_before_release + 2);
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_b);
    CHECK_FALSE(controller.ActiveTarget().has_value());
}

TEST_CASE("Acquire releases active target when target disappears and Release re-enumerates on failure",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_target_loss"};
    const auto marker = temp_dir / "marker.txt";

    DisplayHdrTarget monitor_a{0x1234U, 0, 10U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_a_rebound{0x5678U, 0, 99U, R"(\\?\DISPLAY#MON_A)"};
    bool target_present = true;
    bool hdr_a = false;
    bool use_rebound_target = false;

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> {
            if (!target_present) {
                return std::nullopt;
            }
            return use_rebound_target ? monitor_a_rebound : monitor_a;
        },
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> {
            return {use_rebound_target ? monitor_a_rebound : monitor_a};
        },
        .query_state = [&](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            const DisplayHdrTarget& live_target = use_rebound_target ? monitor_a_rebound : monitor_a;
            if (t != live_target) {
                return false;
            }
            hdr_a = enable;
            return true;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {4242U, 999999U}; },
        .is_process_alive = [](u64, u64) { return false; },
    };

    WindowsHdrSwitchController controller{backend};
    REQUIRE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::Auto, true, marker));
    REQUIRE(hdr_a);
    REQUIRE(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_a});

    // Losing target (minimized / off-screen / clone) releases active_target and removes marker.
    target_present = false;
    CHECK_FALSE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::Auto, true, marker));
    CHECK_FALSE(hdr_a);
    CHECK_FALSE(controller.ActiveTarget().has_value());
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status ==
          HdrRestoreMarkerStatus::MissingOrCompleted);

    // Re-acquire, then rebind LUID/target_id while keeping monitor_device_path: Release retries
    // after re-enumerating active targets and restores SDR cleanly.
    target_present = true;
    REQUIRE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::Auto, true, marker));
    REQUIRE(hdr_a);
    use_rebound_target = true;
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_a);
    CHECK_FALSE(controller.ActiveTarget().has_value());
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status ==
          HdrRestoreMarkerStatus::MissingOrCompleted);
}

TEST_CASE("Acquire recovers dead-owner marker when monitor is connected and respects live owners",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_dead_owner_acquire"};
    const auto marker = temp_dir / "marker.txt";

    const DisplayHdrTarget monitor_a{0x1234U, 0, 10U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_b{0x1234U, 0, 20U, R"(\\?\DISPLAY#MON_B)"};
    void* const win_a = reinterpret_cast<void*>(1);
    void* const win_b = reinterpret_cast<void*>(2);
    bool owner_alive = true;
    bool hdr_a = true;
    bool hdr_b = false;

    REQUIRE(Common::WriteHdrRestoreMarker(
        marker, HdrRestoreRecord{.target = monitor_a, .owner_pid = 1111U, .owner_start_time = 2222U}));

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void* w) -> std::optional<DisplayHdrTarget> {
            return w == win_b ? monitor_b : monitor_a;
        },
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> {
            return {monitor_a, monitor_b};
        },
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true,
                                        .hdr_enabled = (t == monitor_b) ? hdr_b : hdr_a};
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            if (t == monitor_b) {
                hdr_b = enable;
                return true;
            }
            if (t == monitor_a) {
                hdr_a = enable;
                return true;
            }
            return false;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {3333U, 4444U}; },
        .is_process_alive = [&](u64 pid, u64 start) {
            return owner_alive && pid == 1111U && start == 2222U;
        },
    };

    WindowsHdrSwitchController controller{backend};
    // Live owner blocks Acquire on either monitor.
    CHECK_FALSE(controller.Acquire(win_b, HdrMode::Auto, true, marker));
    CHECK(hdr_a);
    CHECK_FALSE(hdr_b);

    // Once previous owner is dead and Monitor A is connected, Acquire on Monitor B recovers A
    // immediately and acquires B.
    owner_alive = false;
    REQUIRE(controller.Acquire(win_b, HdrMode::Auto, true, marker));
    CHECK_FALSE(hdr_a);
    CHECK(hdr_b);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_b});
    const auto rec_b = Common::ReadHdrRestoreMarker(marker);
    REQUIRE(rec_b.has_value());
    CHECK(rec_b->target == monitor_b);
    CHECK(rec_b->owner_pid == 3333U);
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_b);

    // Dead owner on same monitor A: Acquire recovers A from HDR -> SDR and re-acquires A.
    hdr_a = true;
    REQUIRE(Common::WriteHdrRestoreMarker(
        marker, HdrRestoreRecord{.target = monitor_a, .owner_pid = 1111U, .owner_start_time = 2222U}));
    REQUIRE(controller.Acquire(win_a, HdrMode::Auto, true, marker));
    CHECK(hdr_a);
    const auto rec_a = Common::ReadHdrRestoreMarker(marker);
    REQUIRE(rec_a.has_value());
    CHECK(rec_a->target == monitor_a);
    CHECK(rec_a->owner_pid == 3333U);
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_a);
}

TEST_CASE("Disconnected dead-owner monitor uses companion marker without blocking another monitor "
          "and recovers on reconnect",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_companion_marker"};
    const auto marker = temp_dir / "marker.txt";

    const DisplayHdrTarget monitor_a_old{0x1111U, 0, 10U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_a_reconnected{0x9999U, 1, 77U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_b{0x1234U, 0, 20U, R"(\\?\DISPLAY#MON_B)"};
    void* const win_a = reinterpret_cast<void*>(1);
    void* const win_b = reinterpret_cast<void*>(2);

    bool monitor_a_connected = false;
    bool hdr_a = true;
    bool hdr_b = false;
    bool current_owner_alive = true;

    REQUIRE(Common::WriteHdrRestoreMarker(
        marker,
        HdrRestoreRecord{.target = monitor_a_old, .owner_pid = 1111U, .owner_start_time = 2222U}));

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void* w) -> std::optional<DisplayHdrTarget> {
            if (w == win_a) {
                return monitor_a_connected ? std::optional<DisplayHdrTarget>{monitor_a_reconnected}
                                           : std::nullopt;
            }
            return monitor_b;
        },
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> {
            if (monitor_a_connected) {
                return {monitor_a_reconnected, monitor_b};
            }
            return {monitor_b};
        },
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            if (t == monitor_b) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_b};
            }
            if (t == monitor_a_reconnected) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
            }
            return std::nullopt;
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            if (t == monitor_b) {
                hdr_b = enable;
                return true;
            }
            if (t == monitor_a_reconnected) {
                hdr_a = enable;
                return true;
            }
            return false;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {3333U, 4444U}; },
        .is_process_alive = [&](u64 pid, u64 start) {
            return current_owner_alive && pid == 3333U && start == 4444U;
        },
    };

    const auto count_companion_markers = [&]() {
        int count = 0;
        for (const auto& entry : std::filesystem::directory_iterator(temp_dir.Path())) {
            const std::string name = entry.path().filename().string();
            if (name.starts_with("hdr_restore_") && name.ends_with(".txt")) {
                ++count;
            }
        }
        return count;
    };

    // Dead owner's Monitor A is disconnected -> Monitor B acquires cleanly and Monitor A's record
    // is preserved in a companion marker file.
    WindowsHdrSwitchController controller{backend};
    REQUIRE(controller.Acquire(win_b, HdrMode::Auto, true, marker));
    CHECK(hdr_b);
    CHECK(hdr_a);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_b});
    CHECK(count_companion_markers() == 1);
    const auto rec_b = Common::ReadHdrRestoreMarker(marker);
    REQUIRE(rec_b.has_value());
    CHECK(rec_b->target == monitor_b);

    // While Monitor B is live-owned and Monitor A is still disconnected, recovery leaves both alone.
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK(hdr_b);
    CHECK(hdr_a);
    CHECK(count_companion_markers() == 1);

    // Monitor B releases cleanly, Monitor A is still disconnected -> companion stays pending.
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_b);
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK(hdr_a);
    CHECK(count_companion_markers() == 1);

    // Monitor A reconnects under new LUID/target -> RecoverPendingRestore recovers A via companion.
    monitor_a_connected = true;
    REQUIRE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK_FALSE(hdr_a);
    CHECK(count_companion_markers() == 0);

    // Hotplug path: if Monitor A is in companion marker and Acquire runs on A before startup
    // recovery, Acquire recovers the companion marker and acquires Monitor A cleanly.
    monitor_a_connected = false;
    hdr_a = true;
    REQUIRE(Common::WriteHdrRestoreMarker(
        marker,
        HdrRestoreRecord{.target = monitor_a_old, .owner_pid = 1111U, .owner_start_time = 2222U}));
    REQUIRE(controller.Acquire(win_b, HdrMode::Auto, true, marker));
    REQUIRE(controller.Release());
    REQUIRE(count_companion_markers() == 1);
    monitor_a_connected = true;
    REQUIRE(controller.Acquire(win_a, HdrMode::Auto, true, marker));
    CHECK(hdr_a);
    CHECK(count_companion_markers() == 0);
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_a);
}

TEST_CASE("RecoverPendingRestore leaves unrelated hdr_restore_* files untouched",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_companion_strict_name"};
    const auto marker = temp_dir / "marker.txt";
    const auto notes = temp_dir / "hdr_restore_notes.txt";
    const auto bad_hex = temp_dir / "hdr_restore_0123456789abcdeg.txt";
    const auto short_hex = temp_dir / "hdr_restore_0123456789abcdef.dat";

    const auto write_text = [](const std::filesystem::path& path, const std::string& content) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        REQUIRE(out.is_open());
        out << content;
    };
    const auto read_text = [](const std::filesystem::path& path) {
        std::ifstream in(path, std::ios::binary);
        REQUIRE(in.is_open());
        return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    };

    write_text(notes, "user notes\n");
    write_text(bad_hex, "not a companion marker\n");
    write_text(short_hex, "wrong extension\n");

    const DisplayHdrTarget monitor_a{0x1234U, 0, 10U, R"(\\?\DISPLAY#MON_A)"};
    bool hdr_a = true;
    REQUIRE(Common::WriteHdrRestoreMarker(
        marker, HdrRestoreRecord{.target = monitor_a, .owner_pid = 1111U, .owner_start_time = 2222U}));

    DisplayHdrSwitchBackend backend{
        .resolve_target = {},
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> { return {monitor_a}; },
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            if (t == monitor_a) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
            }
            return std::nullopt;
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            if (t == monitor_a) {
                hdr_a = enable;
                return true;
            }
            return false;
        },
        .current_process_identity = {},
        .is_process_alive = [](u64, u64) { return false; },
    };

    REQUIRE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK_FALSE(hdr_a);
    CHECK(std::filesystem::exists(notes));
    CHECK(read_text(notes) == "user notes\n");
    CHECK(std::filesystem::exists(bad_hex));
    CHECK(read_text(bad_hex) == "not a companion marker\n");
    CHECK(std::filesystem::exists(short_hex));
    CHECK(read_text(short_hex) == "wrong extension\n");
}

TEST_CASE("Release verifies monitor_device_path before toggling SDR and preserves marker when disconnected",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_release_device_path"};
    const auto marker = temp_dir / "marker.txt";

    const DisplayHdrTarget monitor_a{0x1234U, 0, 10U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_b_reused_id{0x1234U, 0, 10U, R"(\\?\DISPLAY#MON_B)"};
    const DisplayHdrTarget monitor_a_new_id{0x1234U, 0, 77U, R"(\\?\DISPLAY#MON_A)"};
    void* const win = reinterpret_cast<void*>(1);

    enum class Topology {
        OriginalA,
        ReplacedWithBOnSameId,
        BothWithAMovedToNewId,
    };
    Topology topology = Topology::OriginalA;
    bool hdr_a = false;
    bool hdr_b = true;
    std::vector<std::pair<DisplayHdrTarget, bool>> set_calls;

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> {
            switch (topology) {
            case Topology::OriginalA:
                return monitor_a;
            case Topology::ReplacedWithBOnSameId:
                return monitor_b_reused_id;
            case Topology::BothWithAMovedToNewId:
                return monitor_a_new_id;
            }
            return std::nullopt;
        },
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> {
            switch (topology) {
            case Topology::OriginalA:
                return {monitor_a};
            case Topology::ReplacedWithBOnSameId:
                return {monitor_b_reused_id};
            case Topology::BothWithAMovedToNewId:
                return {monitor_b_reused_id, monitor_a_new_id};
            }
            return {};
        },
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            if (t.monitor_device_path == monitor_a.monitor_device_path) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
            }
            if (t.monitor_device_path == monitor_b_reused_id.monitor_device_path) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_b};
            }
            return std::nullopt;
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            set_calls.emplace_back(t, enable);
            if (t.monitor_device_path == monitor_a.monitor_device_path) {
                hdr_a = enable;
                return true;
            }
            if (t.monitor_device_path == monitor_b_reused_id.monitor_device_path) {
                hdr_b = enable;
                return true;
            }
            return false;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {4242U, 999999U}; },
        .is_process_alive = [](u64, u64) { return false; },
    };

    WindowsHdrSwitchController controller{backend};
    REQUIRE(controller.Acquire(win, HdrMode::Auto, true, marker));
    REQUIRE(hdr_a);
    set_calls.clear();

    // Monitor A disconnected and Monitor B reused (0x1234, 0, 10U): Release must refuse to touch
    // Monitor B and must preserve the pending restore marker for Monitor A.
    topology = Topology::ReplacedWithBOnSameId;
    CHECK_FALSE(controller.Release());
    CHECK(set_calls.empty());
    CHECK(hdr_b);
    CHECK(hdr_a);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_a});
    const auto pending = Common::ReadHdrRestoreMarker(marker);
    REQUIRE(pending.has_value());
    CHECK(pending->target == monitor_a);

    // Monitor A reconnects at a new target_id while B holds the old target_id: Release restores A
    // via its verified new target without touching B.
    topology = Topology::BothWithAMovedToNewId;
    REQUIRE(controller.Release());
    REQUIRE(set_calls.size() == 1);
    CHECK(set_calls[0].first == monitor_a_new_id);
    CHECK_FALSE(set_calls[0].second);
    CHECK_FALSE(hdr_a);
    CHECK(hdr_b);
    CHECK_FALSE(controller.ActiveTarget().has_value());
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status ==
          HdrRestoreMarkerStatus::MissingOrCompleted);
}

TEST_CASE("Acquire re-resolves target window when window moves during crash recovery",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_acquire_reresolve"};
    const auto marker = temp_dir / "marker.txt";

    const DisplayHdrTarget monitor_a{0x1234U, 0, 10U, R"(\\?\DISPLAY#MON_A)"};
    const DisplayHdrTarget monitor_b{0x1234U, 0, 20U, R"(\\?\DISPLAY#MON_B)"};
    void* const win = reinterpret_cast<void*>(1);

    bool hdr_a = true;
    bool hdr_b = false;
    bool window_on_b = false;
    bool disappear_during_recovery = false;

    REQUIRE(Common::WriteHdrRestoreMarker(
        marker, HdrRestoreRecord{.target = monitor_a, .owner_pid = 1111U, .owner_start_time = 2222U}));

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> {
            if (disappear_during_recovery && !hdr_a) {
                return std::nullopt;
            }
            return window_on_b ? monitor_b : monitor_a;
        },
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> {
            return {monitor_a, monitor_b};
        },
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            if (t == monitor_a) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
            }
            if (t == monitor_b) {
                return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_b};
            }
            return std::nullopt;
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            if (t == monitor_a) {
                hdr_a = enable;
                if (!enable) {
                    // Simulate window moving from Monitor A to Monitor B during recovery.
                    window_on_b = true;
                }
                return true;
            }
            if (t == monitor_b) {
                hdr_b = enable;
                return true;
            }
            return false;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {3333U, 4444U}; },
        .is_process_alive = [](u64, u64) { return false; },
    };

    WindowsHdrSwitchController controller{backend};
    REQUIRE(controller.Acquire(win, HdrMode::Auto, true, marker));
    CHECK_FALSE(hdr_a);
    CHECK(hdr_b);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{monitor_b});
    const auto rec = Common::ReadHdrRestoreMarker(marker);
    REQUIRE(rec.has_value());
    CHECK(rec->target == monitor_b);
    CHECK(rec->owner_pid == 3333U);
    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_b);

    // If the window disappears (off-screen/minimized) during recovery, Acquire aborts cleanly.
    hdr_a = true;
    window_on_b = false;
    disappear_during_recovery = true;
    REQUIRE(Common::WriteHdrRestoreMarker(
        marker, HdrRestoreRecord{.target = monitor_a, .owner_pid = 1111U, .owner_start_time = 2222U}));
    CHECK_FALSE(controller.Acquire(win, HdrMode::Auto, true, marker));
    CHECK_FALSE(hdr_a);
    CHECK_FALSE(hdr_b);
    CHECK_FALSE(controller.ActiveTarget().has_value());
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status ==
          HdrRestoreMarkerStatus::MissingOrCompleted);
}

TEST_CASE("DisplayHdrMonitor updates Current() immediately on mid-session auto_switch disable and "
          "ReleaseAutoHdr",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_monitor_midsession"};
    const auto marker = temp_dir / "hdr_restore_state.txt";
    const DisplayHdrTarget monitor_a{0x2468U, 1, 42U, R"(\\?\DISPLAY#MID_A)"};
    void* const win_a = reinterpret_cast<void*>(1);
    bool hdr_a = false;

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> { return monitor_a; },
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> { return {monitor_a}; },
        .query_state = [&](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            if (t != monitor_a) {
                return false;
            }
            hdr_a = enable;
            return true;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {7001U, 9001U}; },
        .is_process_alive = [](u64, u64) { return false; },
    };

    const auto sampler = [&](void*)
        -> std::pair<std::optional<DisplayHdrInfo>, std::optional<DisplayHdrTarget>> {
        return {
            DisplayHdrInfo{
                .hdr_enabled = hdr_a,
                .max_luminance = hdr_a ? 1000.0f : 270.0f,
                .sdr_white_level = hdr_a ? 200.0f : 80.0f,
            },
            monitor_a,
        };
    };

    Common::DisplayHdrMonitor monitor{backend, sampler};
    monitor.Update(sampler(win_a).first, monitor_a);
    REQUIRE(monitor.Current().has_value());
    CHECK_FALSE(monitor.Current()->hdr_enabled);

    // Enabling auto-HDR switches monitor_a on and samples HDR into Current().
    REQUIRE(monitor.AcquireAutoHdr(win_a, HdrMode::Auto, true, marker));
    CHECK(hdr_a);
    CHECK(monitor.HasPendingAutoHdr());
    REQUIRE(monitor.Current().has_value());
    CHECK(monitor.Current()->hdr_enabled);
    CHECK(ResolveHdrOutput(monitor.Current(), HdrMode::Auto, 0, 0).enabled);

    // Unchecking hdr_auto_switch_windows mid-session restores SDR AND immediately refreshes
    // Current() to SDR so Vulkan swapchain selection falls back to SDR instead of staying HDR10.
    const u64 gen_before_disable = monitor.Generation();
    CHECK_FALSE(monitor.AcquireAutoHdr(win_a, HdrMode::Auto, false, marker));
    CHECK_FALSE(hdr_a);
    CHECK_FALSE(monitor.HasPendingAutoHdr());
    REQUIRE(monitor.Current().has_value());
    CHECK_FALSE(monitor.Current()->hdr_enabled);
    CHECK(monitor.Generation() > gen_before_disable);
    CHECK_FALSE(ResolveHdrOutput(monitor.Current(), HdrMode::Auto, 0, 0).enabled);

    // Re-acquiring and calling ReleaseAutoHdr (as ChooseOutputFormat does when Vulkan surface has
    // no HDR format) also restores SDR and updates Current() immediately.
    REQUIRE(monitor.AcquireAutoHdr(win_a, HdrMode::Auto, true, marker));
    REQUIRE(monitor.Current().has_value());
    CHECK(monitor.Current()->hdr_enabled);
    monitor.ReleaseAutoHdr();
    CHECK_FALSE(hdr_a);
    CHECK_FALSE(monitor.HasPendingAutoHdr());
    REQUIRE(monitor.Current().has_value());
    CHECK_FALSE(monitor.Current()->hdr_enabled);
}

TEST_CASE("Crash-filter TryRelease restores SDR lock-free without touching marker filesystem",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_crash_try_release"};
    const auto marker = temp_dir / "hdr_restore_state.txt";
    const DisplayHdrTarget monitor_a{0xABCD1234U, -7, 99U, R"(\\?\DISPLAY#CRASH_A)"};
    void* const win_a = reinterpret_cast<void*>(1);
    bool hdr_a = false;

    struct CrashCtx {
        bool fail_crash_restore{false};
        int calls{0};
        u32 last_luid_low{0};
        s32 last_luid_high{0};
        u32 last_target_id{0};
        bool* hdr_flag{nullptr};
    } crash_ctx{.hdr_flag = &hdr_a};

    const auto crash_callback = [](u32 low, s32 high, u32 id, void* raw) noexcept -> bool {
        auto* ctx = static_cast<CrashCtx*>(raw);
        ++ctx->calls;
        ctx->last_luid_low = low;
        ctx->last_luid_high = high;
        ctx->last_target_id = id;
        if (ctx->fail_crash_restore) {
            return false;
        }
        *ctx->hdr_flag = false;
        return true;
    };

    WindowsHdrSwitchController* controller_ptr = nullptr;

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> { return monitor_a; },
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> { return {monitor_a}; },
        .query_state = [&](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
        },
        .set_state = [&](const DisplayHdrTarget&, bool enable) {
            hdr_a = enable;
            return true;
        },
        .current_process_identity = []() -> std::pair<u64, u64> { return {5555U, 6666U}; },
        .is_process_alive = [](u64, u64) { return false; },
        .crash_set_sdr = crash_callback,
        .crash_user_data = &crash_ctx,
    };

    // Disarmed TryRelease is a no-op.
    WindowsHdrSwitchController controller{backend};
    controller_ptr = &controller;
    CHECK_FALSE(controller.TryRelease());
    CHECK(crash_ctx.calls == 0);

    REQUIRE(controller.Acquire(win_a, HdrMode::Auto, true, marker));
    REQUIRE(hdr_a);

    // Failed crash_set_sdr re-arms so a follow-up console/exception handler can still retry.
    crash_ctx.fail_crash_restore = true;
    CHECK_FALSE(controller.TryRelease());
    CHECK(crash_ctx.calls == 1);
    CHECK(hdr_a);

    // Succeeding TryRelease restores SDR via the POD snapshot ONLY and leaves the marker intact on
    // disk (zero filesystem / iostream / heap operations inside SetUnhandledExceptionFilter).
    crash_ctx.fail_crash_restore = false;
    REQUIRE(controller.TryRelease());
    CHECK(crash_ctx.calls == 2);
    CHECK(crash_ctx.last_luid_low == monitor_a.adapter_luid_low);
    CHECK(crash_ctx.last_luid_high == monitor_a.adapter_luid_high);
    CHECK(crash_ctx.last_target_id == monitor_a.target_id);
    CHECK_FALSE(hdr_a);
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status == HdrRestoreMarkerStatus::Valid);

    // Second TryRelease is disarmed (idempotent).
    CHECK_FALSE(controller.TryRelease());
    CHECK(crash_ctx.calls == 2);

    // Simulate next launch after crash: RecoverPendingRestore sees monitor already in SDR and
    // cleans up the leftover marker (and lock file) without extra set_state calls.
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status ==
          HdrRestoreMarkerStatus::MissingOrCompleted);
    std::filesystem::path lock_path = marker;
    lock_path += ".lock";
    CHECK_FALSE(std::filesystem::exists(lock_path));

    // Also verify TryRelease works without deadlocking even when controller.mutex is already held
    // on the crashing thread (e.g. an unhandled exception firing mid-Release).
    DisplayHdrSwitchBackend reentrant_backend = backend;
    bool simulated_crash_fired = false;
    reentrant_backend.set_state = [&](const DisplayHdrTarget&, bool enable) {
        if (enable) {
            hdr_a = true;
            return true;
        }
        // Simulate crash filter firing while Release() holds controller.mutex!
        simulated_crash_fired = true;
        REQUIRE(controller_ptr != nullptr);
        REQUIRE(controller_ptr->TryRelease());
        return true;
    };
    WindowsHdrSwitchController crash_under_lock{reentrant_backend};
    controller_ptr = &crash_under_lock;
    REQUIRE(crash_under_lock.Acquire(win_a, HdrMode::Auto, true, marker));
    REQUIRE(hdr_a);
    REQUIRE(crash_under_lock.Release());
    CHECK(simulated_crash_fired);
    CHECK_FALSE(hdr_a);
}

TEST_CASE("RecoverPendingRestore does not pre-create ConfigDir or .lock on a clean first run",
          "[common][display_hdr]") {
    const Tests::TempDir temp_dir{"hdr_clean_first_run"};
    const auto fresh_config_dir = temp_dir / "lichii" / "config";
    const auto marker = fresh_config_dir / "hdr_restore_state.txt";
    auto lock_file = marker;
    lock_file += ".lock";

    REQUIRE_FALSE(std::filesystem::exists(temp_dir / "lichii"));

    const DisplayHdrSwitchBackend backend = Common::NativeDisplayHdrSwitchBackend();
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK_FALSE(std::filesystem::exists(fresh_config_dir));
    CHECK_FALSE(std::filesystem::exists(temp_dir / "lichii"));
    CHECK_FALSE(std::filesystem::exists(lock_file));

    // Even when ConfigDir already exists without a pending marker, no .lock file is created.
    std::filesystem::create_directories(fresh_config_dir);
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK_FALSE(std::filesystem::exists(lock_file));
}

TEST_CASE("Pre-boot ERROR_ACCESS_DENIED PID reuse is treated as dead while current-boot access "
          "denied stays protected",
          "[common][display_hdr]") {
    // 2026-12-21 wall-clock FILETIME (~134,424,000,000,000,000) with 10 minutes uptime.
    constexpr u64 now_ft = 134424000000000000ULL;
    constexpr u64 uptime_ms = 10ULL * 60ULL * 1000ULL;
    const u64 boot_ft = Common::EstimateSystemBootFileTime(now_ft, uptime_ms);
    REQUIRE(boot_ft == now_ft - uptime_ms * 10000ULL);

    // Pre-boot owner_start_time: PID was reused by a protected process after reboot -> dead!
    CHECK_FALSE(Common::IsOwnerAliveOnAccessDenied(boot_ft - 1ULL, boot_ft));
    // Post-boot owner_start_time: could be a live elevated Lichii session -> alive!
    CHECK(Common::IsOwnerAliveOnAccessDenied(boot_ft, boot_ft));
    CHECK(Common::IsOwnerAliveOnAccessDenied(boot_ft + 50000ULL, boot_ft));
    // Legacy/unknown start_time (0): conservatively treated as alive.
    CHECK(Common::IsOwnerAliveOnAccessDenied(0ULL, boot_ft));

    // Verify end-to-end through RecoverPendingRestore with an access-denied liveness check.
    const Tests::TempDir temp_dir{"hdr_access_denied_reboot"};
    const auto marker = temp_dir / "hdr_restore_state.txt";
    const DisplayHdrTarget monitor_a{0x1234U, 0, 10U, R"(\\?\DISPLAY#MON_A)"};
    bool hdr_a = true;

    DisplayHdrSwitchBackend backend{
        .resolve_target = {},
        .enumerate_targets = [&]() -> std::vector<DisplayHdrTarget> { return {monitor_a}; },
        .query_state = [&](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_a};
        },
        .set_state = [&](const DisplayHdrTarget&, bool enable) {
            hdr_a = enable;
            return true;
        },
        .current_process_identity = {},
        .is_process_alive = [&](u64, u64 start_time) {
            // Simulate OpenProcess failing with ERROR_ACCESS_DENIED on reused PID 704.
            return Common::IsOwnerAliveOnAccessDenied(start_time, boot_ft);
        },
    };

    // Current-boot elevated owner is respected.
    REQUIRE(Common::WriteHdrRestoreMarker(
        marker,
        HdrRestoreRecord{.target = monitor_a, .owner_pid = 704U, .owner_start_time = boot_ft + 10U}));
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK(hdr_a);

    // Pre-boot owner whose PID 704 was reused by an elevated service after reboot is recovered!
    REQUIRE(Common::WriteHdrRestoreMarker(
        marker,
        HdrRestoreRecord{.target = monitor_a, .owner_pid = 704U, .owner_start_time = boot_ft - 10U}));
    REQUIRE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK_FALSE(hdr_a);
    CHECK(Common::ReadHdrRestoreMarkerState(marker).status ==
          HdrRestoreMarkerStatus::MissingOrCompleted);

#ifdef _WIN32
    const auto native = Common::NativeDisplayHdrSwitchBackend();
    const auto [self_pid, self_start] = native.current_process_identity();
    CHECK(native.is_process_alive(self_pid, self_start));
    CHECK_FALSE(native.is_process_alive(self_pid, 1ULL));
    // System PID 4 with pre-boot timestamp (1 = 1601-01-01) must report dead regardless of whether
    // OpenProcess returns ERROR_ACCESS_DENIED or succeeds.
    CHECK_FALSE(native.is_process_alive(4ULL, 1ULL));
#endif
}
