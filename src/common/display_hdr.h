// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/settings_enums.h"

namespace Common {

/// What the host reports for the monitor showing a window.
struct DisplayHdrInfo {
    bool hdr_enabled{};      ///< The desktop runs the monitor in BT.2020 PQ (Windows HDR on).
    float max_luminance{};   ///< Peak luminance in nits from the monitor's EDID (0 if unknown).
    float sdr_white_level{}; ///< Nits the desktop shows SDR white at (0 if unknown).

    bool operator==(const DisplayHdrInfo&) const = default;
};

/// Queries the monitor that shows window (an HWND on Windows). Returns nullopt when the platform
/// has no such query or the window is on no known monitor.
std::optional<DisplayHdrInfo> QueryDisplayHdr(void* window);

/// Identifies one active monitor target in Windows DisplayConfig, plus a persistent monitor
/// device path that survives LUID changes across reboots.
struct DisplayHdrTarget {
    u32 adapter_luid_low{};
    s32 adapter_luid_high{};
    u32 target_id{};
    std::string monitor_device_path;

    bool operator==(const DisplayHdrTarget&) const = default;
};

/// Crash-recovery record written before switching a monitor into Windows HDR.
struct HdrRestoreRecord {
    DisplayHdrTarget target;
    u64 owner_pid{};
    u64 owner_start_time{};

    bool operator==(const HdrRestoreRecord&) const = default;
};

enum class HdrRestoreMarkerStatus {
    MissingOrCompleted,
    Malformed,
    IoError,
    Valid,
};

struct HdrRestoreMarkerRead {
    HdrRestoreMarkerStatus status{HdrRestoreMarkerStatus::MissingOrCompleted};
    std::optional<HdrRestoreRecord> record;
};

/// HDR capability and user state reported for a DisplayConfig target.
struct DisplayHdrCapability {
    bool hdr_supported{};
    bool hdr_enabled{};

    bool operator==(const DisplayHdrCapability&) const = default;
};

/// Backend hooks for WindowsHdrSwitchController (real Win32 DisplayConfig in production, fake
/// callbacks in unit tests).
struct DisplayHdrSwitchBackend {
    using CrashRestoreFn = bool (*)(u32 adapter_luid_low, s32 adapter_luid_high, u32 target_id,
                                    void* user_data) noexcept;

    std::function<std::optional<DisplayHdrTarget>(void* window)> resolve_target;
    std::function<std::vector<DisplayHdrTarget>()> enumerate_targets;
    std::function<std::optional<DisplayHdrCapability>(const DisplayHdrTarget& target)> query_state;
    std::function<bool(const DisplayHdrTarget& target, bool enable)> set_state;
    std::function<std::pair<u64, u64>()> current_process_identity;
    std::function<bool(u64 pid, u64 start_time)> is_process_alive;
    CrashRestoreFn crash_set_sdr{nullptr};
    void* crash_user_data{nullptr};
};

/// Estimates OS boot timestamp in Win32 FILETIME (100-ns intervals since 1601-01-01 UTC) from the
/// current wall-clock FILETIME and monotonic uptime in milliseconds.
[[nodiscard]] u64 EstimateSystemBootFileTime(u64 now_filetime_100ns, u64 uptime_ms) noexcept;

/// Decides whether an inaccessible PID (OpenProcess -> ERROR_ACCESS_DENIED) may still belong to
/// the recorded marker owner. An owner started strictly before the current OS boot cannot still be
/// alive (its PID was reused after reboot).
[[nodiscard]] bool IsOwnerAliveOnAccessDenied(u64 owner_start_time,
                                              u64 system_boot_filetime_100ns) noexcept;

/// Crash-safely persists, inspects, or invalidates and removes the SDR restore marker.
bool WriteHdrRestoreMarker(const std::filesystem::path& path, const HdrRestoreRecord& record);
HdrRestoreMarkerRead ReadHdrRestoreMarkerState(const std::filesystem::path& path);
std::optional<HdrRestoreRecord> ReadHdrRestoreMarker(const std::filesystem::path& path);
bool InvalidateAndRemoveHdrRestoreMarker(const std::filesystem::path& path);

/// Manages toggling a single monitor into Windows HDR for a game session and restoring SDR on
/// exit, leaving monitors that were already in HDR untouched.
class WindowsHdrSwitchController {
public:
    explicit WindowsHdrSwitchController(DisplayHdrSwitchBackend backend_);

    bool Acquire(void* window, Settings::HdrMode mode, bool auto_switch_enabled,
                 const std::filesystem::path& marker_path);
    bool Release();
    /// Lock-free, allocation-free, filesystem-free SDR restore safe inside an unhandled-exception
    /// filter; leaves the on-disk marker for RecoverPendingRestore() on next launch.
    bool TryRelease() noexcept;
    [[nodiscard]] std::optional<DisplayHdrTarget> ActiveTarget() const;
    [[nodiscard]] bool HasSwitchedHdrActive() const;

    static bool RecoverPendingRestore(const std::filesystem::path& marker_path,
                                      const DisplayHdrSwitchBackend& recovery_backend);

private:
    enum class CrashTargetState : u8 {
        Disarmed = 0,
        Updating = 1,
        Armed = 2,
    };

    bool ReleaseLocked();
    void ArmCrashTarget(const DisplayHdrTarget& target) noexcept;
    void DisarmCrashTarget() noexcept;

    mutable std::mutex mutex;
    DisplayHdrSwitchBackend backend;
    std::optional<DisplayHdrTarget> active_target;
    std::optional<HdrRestoreRecord> active_record;
    std::filesystem::path active_marker_path;
    bool sdr_restored{false};
    std::atomic<CrashTargetState> crash_target_state{CrashTargetState::Disarmed};
    std::atomic<u32> crash_adapter_luid_low{0};
    std::atomic<s32> crash_adapter_luid_high{0};
    std::atomic<u32> crash_target_id{0};
};

/// Returns the native Win32 DisplayConfig backend on Windows (no-op backend on other platforms).
DisplayHdrSwitchBackend NativeDisplayHdrSwitchBackend();

/// Follows the HDR state of the monitor that shows a window. Win32 has no change notification for
/// it: Microsoft's guidance is to re-read DXGI_OUTPUT_DESC1 once IDXGIFactory1::IsCurrent turns
/// false, and to re-check when the window moves to another display. Windows HDR toggles and
/// output changes invalidate the factory; the SDR content brightness and a new HDR calibration
/// profile may not, so a background thread re-reads the whole state every 500 ms, each time through
/// a new DXGI factory. Readers only load the cached state.
class DisplayHdrMonitor {
public:
    using SampleFn =
        std::function<std::pair<std::optional<DisplayHdrInfo>, std::optional<DisplayHdrTarget>>(
            void* window)>;

    DisplayHdrMonitor();
    explicit DisplayHdrMonitor(DisplayHdrSwitchBackend switch_backend, SampleFn sampler = {});
    ~DisplayHdrMonitor();

    DisplayHdrMonitor(const DisplayHdrMonitor&) = delete;
    DisplayHdrMonitor& operator=(const DisplayHdrMonitor&) = delete;

    /// The process-wide monitor, shared by the display service and the presenter.
    static DisplayHdrMonitor& Instance();

    /// Follows window from now on (an HWND on Windows); reads its state at once the first time.
    /// Does nothing on hosts without a query.
    void Watch(void* window);

    /// The last reading; nullopt before Watch, on hosts without a query, or off any monitor.
    [[nodiscard]] std::optional<DisplayHdrInfo> Current() const;

    /// Counts the changes of Current() or the window's active display target.
    [[nodiscard]] u64 Generation() const {
        return generation.load(std::memory_order_acquire);
    }

    /// Stores a reading; returns true, and bumps the generation, when it differs from the last.
    bool Update(const std::optional<DisplayHdrInfo>& info);

    /// Stores both display info and active target; bumps generation when either changes.
    bool Update(const std::optional<DisplayHdrInfo>& info,
                const std::optional<DisplayHdrTarget>& target);

    /// Stores info/target only if generation still equals expected_generation under the lock.
    bool UpdateIfUnchanged(u64 expected_generation, const std::optional<DisplayHdrInfo>& info,
                           const std::optional<DisplayHdrTarget>& target);

    /// Whether the host swapchain currently presents HDR (HDR10 or scRGB). Set by the presenter
    /// whenever it creates a swapchain; a change bumps the generation.
    void SetPresentingHdr(bool hdr);
    [[nodiscard]] bool PresentingHdr() const {
        return presenting_hdr.load(std::memory_order_acquire);
    }

    /// Switches the game monitor to Windows HDR when auto_switch is enabled, mode is Auto/On, and
    /// the monitor supports HDR but is currently in SDR. Waits briefly for DXGI to reflect HDR.
    bool AcquireAutoHdr(void* window, Settings::HdrMode mode, bool auto_switch,
                        const std::filesystem::path& marker_path);

    /// Restores SDR on the monitor switched by AcquireAutoHdr (no-op if Lichii did not switch it).
    void ReleaseAutoHdr();

    /// Restores SDR via hdr_switch without sampling DXGI or updating cached display state.
    void ReleaseAutoHdrWithoutSample();

    /// Lock-free, heap-free, filesystem-free variant for unhandled-exception and console-control
    /// handlers.
    void TryReleaseAutoHdr() noexcept;

    [[nodiscard]] bool HasPendingAutoHdr() const;

    /// Restores SDR if a previous run left a pending restore marker after a crash or power loss.
    static bool RecoverPendingHdrRestore(const std::filesystem::path& marker_path);

private:
    explicit DisplayHdrMonitor(bool install_process_handlers);
    void Run(std::stop_token stop);

    mutable std::mutex mutex;
    std::optional<DisplayHdrInfo> current;
    std::optional<DisplayHdrTarget> current_target;
    std::atomic<u64> generation{};
    std::atomic<void*> window{};
    std::atomic<void*> auto_hdr_window{};
    std::atomic<bool> presenting_hdr{};
    bool install_restore_handlers{false};
    SampleFn sample_fn;
    WindowsHdrSwitchController hdr_switch;
    std::jthread thread;
};

/// HDR output as reported to a guest that asks for the display's HDR status.
struct HdrOutput {
    bool enabled{};
    u16 peak_luminance{};  ///< nits
    u16 reference_white{}; ///< nits, at most peak_luminance
};

/// Combines the HDR settings with the display state. Off and On decide alone; Auto turns HDR on
/// only while the host reports the monitor in HDR. Luminance settings of 0 follow the monitor.
HdrOutput ResolveHdrOutput(const std::optional<DisplayHdrInfo>& display, Settings::HdrMode mode,
                           u16 peak_setting, u16 reference_white_setting);

/// What the guest is told: ResolveHdrOutput, but HDR only while the host swapchain really
/// presents HDR, so a game never renders PQ into an SDR swapchain.
HdrOutput ResolveGuestHdrOutput(const std::optional<DisplayHdrInfo>& display,
                                Settings::HdrMode mode, u16 peak_setting,
                                u16 reference_white_setting, bool presenting_hdr);

} // namespace Common
