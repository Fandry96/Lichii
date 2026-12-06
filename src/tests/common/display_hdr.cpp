// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/display_hdr.h"

using Common::DisplayHdrInfo;
using Common::ResolveHdrOutput;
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

TEST_CASE("The HDR monitor counts only real changes", "[display_hdr]") {
    Common::DisplayHdrMonitor monitor;
    REQUIRE_FALSE(monitor.Current().has_value());
    REQUIRE(monitor.Generation() == 0);
    const DisplayHdrInfo hdr{
        .hdr_enabled = true, .max_luminance = 1000.0f, .sdr_white_level = 240.0f};
    REQUIRE(monitor.Update(hdr));
    REQUIRE(monitor.Generation() == 1);
    REQUIRE_FALSE(monitor.Update(hdr)); // the same reading every 500 ms
    REQUIRE(monitor.Generation() == 1);
    // Windows HDR off, then a new calibration peak, then the window off every monitor.
    REQUIRE(monitor.Update(
        DisplayHdrInfo{.hdr_enabled = false, .max_luminance = 1000.0f, .sdr_white_level = 240.0f}));
    REQUIRE(monitor.Update(
        DisplayHdrInfo{.hdr_enabled = false, .max_luminance = 800.0f, .sdr_white_level = 240.0f}));
    REQUIRE(monitor.Update(std::nullopt));
    REQUIRE(monitor.Generation() == 4);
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
    // Windows HDR on, but the surface had no HDR pair: the swapchain stayed SDR.
    REQUIRE_FALSE(ResolveGuestHdrOutput(hdr, HdrMode::Auto, 0, 0, false).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(sdr, HdrMode::Auto, 0, 0, true).enabled);
    REQUIRE(ResolveGuestHdrOutput(sdr, HdrMode::On, 0, 0, true).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(sdr, HdrMode::On, 0, 0, false).enabled);
    REQUIRE_FALSE(ResolveGuestHdrOutput(hdr, HdrMode::Off, 0, 0, true).enabled);
    // The luminance answer does not depend on the swapchain.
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
    monitor.SetPresentingHdr(true); // every swapchain recreation reports again
    REQUIRE(monitor.Generation() == 1);
    monitor.SetPresentingHdr(false);
    REQUIRE(monitor.Generation() == 2);
}

TEST_CASE("Windows auto-HDR switches SDR-capable monitors on and restores SDR on release",
          "[display_hdr]") {
    using Common::DisplayHdrCapability;
    using Common::DisplayHdrSwitchBackend;
    using Common::DisplayHdrTarget;
    using Common::WindowsHdrSwitchController;

    const auto marker =
        std::filesystem::temp_directory_path() / "lichii_test_hdr_restore_basic.txt";
    Common::RemoveHdrRestoreMarker(marker);

    const DisplayHdrTarget target{0x1234U, 0, 4352U};
    bool hdr_on = false;
    std::vector<std::pair<DisplayHdrTarget, bool>> calls;

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> { return target; },
        .query_state = [&](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{.hdr_supported = true, .hdr_enabled = hdr_on};
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            calls.emplace_back(t, enable);
            hdr_on = enable;
            return true;
        },
    };

    WindowsHdrSwitchController controller{backend};
    REQUIRE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::Auto, true, marker));
    CHECK(hdr_on);
    CHECK(controller.ActiveTarget() == std::optional<DisplayHdrTarget>{target});
    CHECK(Common::ReadHdrRestoreMarker(marker) == std::optional<DisplayHdrTarget>{target});
    REQUIRE(calls.size() == 1);
    CHECK(calls[0].first == target);
    CHECK(calls[0].second);

    REQUIRE(controller.Release());
    CHECK_FALSE(hdr_on);
    CHECK_FALSE(controller.ActiveTarget().has_value());
    CHECK_FALSE(Common::ReadHdrRestoreMarker(marker).has_value());
    REQUIRE(calls.size() == 2);
    CHECK(calls[1].first == target);
    CHECK_FALSE(calls[1].second);
}

TEST_CASE("Windows auto-HDR leaves already-HDR or unsupported monitors untouched",
          "[display_hdr]") {
    using Common::DisplayHdrCapability;
    using Common::DisplayHdrSwitchBackend;
    using Common::DisplayHdrTarget;
    using Common::WindowsHdrSwitchController;

    const auto marker =
        std::filesystem::temp_directory_path() / "lichii_test_hdr_restore_noop.txt";
    Common::RemoveHdrRestoreMarker(marker);

    const DisplayHdrTarget target{0x5555U, 1, 100U};
    DisplayHdrCapability cap{.hdr_supported = true, .hdr_enabled = true};
    int set_calls = 0;

    DisplayHdrSwitchBackend backend{
        .resolve_target = [&](void*) -> std::optional<DisplayHdrTarget> { return target; },
        .query_state = [&](const DisplayHdrTarget&) { return cap; },
        .set_state = [&](const DisplayHdrTarget&, bool) {
            ++set_calls;
            return true;
        },
    };

    WindowsHdrSwitchController controller{backend};
    CHECK_FALSE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::Auto, true, marker));
    CHECK_FALSE(controller.Release());
    CHECK(set_calls == 0);
    CHECK_FALSE(Common::ReadHdrRestoreMarker(marker).has_value());

    cap = {.hdr_supported = false, .hdr_enabled = false};
    CHECK_FALSE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::On, true, marker));
    cap = {.hdr_supported = true, .hdr_enabled = false};
    CHECK_FALSE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::Off, true, marker));
    CHECK_FALSE(controller.Acquire(reinterpret_cast<void*>(1), HdrMode::Auto, false, marker));
    CHECK(set_calls == 0);
}

TEST_CASE("Windows auto-HDR recovers SDR from a leftover crash marker", "[display_hdr]") {
    using Common::DisplayHdrCapability;
    using Common::DisplayHdrSwitchBackend;
    using Common::DisplayHdrTarget;
    using Common::WindowsHdrSwitchController;

    const auto marker =
        std::filesystem::temp_directory_path() / "lichii_test_hdr_restore_crash.txt";
    Common::RemoveHdrRestoreMarker(marker);

    const DisplayHdrTarget monitor_a{0x1111U, 0, 10U};
    const DisplayHdrTarget monitor_b{0x1111U, 0, 20U};
    bool monitor_a_hdr = true;
    bool monitor_b_hdr = true;

    REQUIRE(Common::WriteHdrRestoreMarker(marker, monitor_a));

    DisplayHdrSwitchBackend backend{
        .resolve_target = [](void*) -> std::optional<DisplayHdrTarget> { return std::nullopt; },
        .query_state = [&](const DisplayHdrTarget& t) -> std::optional<DisplayHdrCapability> {
            return DisplayHdrCapability{
                .hdr_supported = true,
                .hdr_enabled = (t == monitor_a) ? monitor_a_hdr : monitor_b_hdr,
            };
        },
        .set_state = [&](const DisplayHdrTarget& t, bool enable) {
            if (t == monitor_a) {
                monitor_a_hdr = enable;
                return true;
            }
            if (t == monitor_b) {
                monitor_b_hdr = enable;
                return true;
            }
            return false;
        },
    };

    REQUIRE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
    CHECK_FALSE(monitor_a_hdr);
    CHECK(monitor_b_hdr);
    CHECK_FALSE(Common::ReadHdrRestoreMarker(marker).has_value());
    CHECK_FALSE(WindowsHdrSwitchController::RecoverPendingRestore(marker, backend));
}
