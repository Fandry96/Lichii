// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "common/display_hdr.h"

#ifdef _WIN32
#include <cwchar>
#include <vector>

#include <windows.h>

#include <dxgi1_6.h>
#include <wrl/client.h>
#endif

namespace Common {

#ifdef _WIN32
namespace {

// Windows 11 24H2+ DisplayConfig structs/types (defined explicitly so older Windows SDKs compile).
constexpr auto DisplayConfigGetAdvancedColorInfo2Type =
    static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(15);
constexpr auto DisplayConfigSetHdrStateType = static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(16);
constexpr UINT32 DisplayConfigColorModeHdr = 2U;

struct DisplayConfigGetAdvancedColorInfoV2 {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
    UINT32 color_encoding;
    UINT32 bits_per_color_channel;
    UINT32 active_color_mode;
};
static_assert(sizeof(DisplayConfigGetAdvancedColorInfoV2) == 36);

struct DisplayConfigSetHdrState {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;
};
static_assert(sizeof(DisplayConfigSetHdrState) == 24);

std::optional<DisplayHdrTarget> ResolveTargetForWindow(void* window) {
    if (window == nullptr) {
        return std::nullopt;
    }
    const HMONITOR monitor = MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONULL);
    if (monitor == nullptr) {
        return std::nullopt;
    }
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return std::nullopt;
    }
    UINT32 path_count{}, mode_count{};
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
        ERROR_SUCCESS) {
        return std::nullopt;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    for (UINT32 i = 0; i < path_count; ++i) {
        const auto& path = paths[i];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) {
            continue;
        }
        return DisplayHdrTarget{
            .adapter_luid_low = static_cast<u32>(path.targetInfo.adapterId.LowPart),
            .adapter_luid_high = static_cast<s32>(path.targetInfo.adapterId.HighPart),
            .target_id = static_cast<u32>(path.targetInfo.id),
        };
    }
    return std::nullopt;
}

std::optional<DisplayHdrCapability> QueryTargetHdrCapability(const DisplayHdrTarget& target) {
    LUID adapter_id{};
    adapter_id.LowPart = target.adapter_luid_low;
    adapter_id.HighPart = target.adapter_luid_high;

    DisplayConfigGetAdvancedColorInfoV2 v2{};
    v2.header.type = DisplayConfigGetAdvancedColorInfo2Type;
    v2.header.size = sizeof(v2);
    v2.header.adapterId = adapter_id;
    v2.header.id = target.target_id;
    if (DisplayConfigGetDeviceInfo(&v2.header) == ERROR_SUCCESS) {
        const bool limited_by_policy = (v2.value & (1U << 3)) != 0;
        const bool hdr_supported = (v2.value & (1U << 4)) != 0 && !limited_by_policy;
        const bool hdr_enabled =
            (v2.value & (1U << 5)) != 0 || v2.active_color_mode == DisplayConfigColorModeHdr;
        return DisplayHdrCapability{
            .hdr_supported = hdr_supported,
            .hdr_enabled = hdr_enabled,
        };
    }

    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO v1{};
    v1.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    v1.header.size = sizeof(v1);
    v1.header.adapterId = adapter_id;
    v1.header.id = target.target_id;
    if (DisplayConfigGetDeviceInfo(&v1.header) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    const bool hdr_supported = v1.advancedColorSupported != 0 && v1.advancedColorForceDisabled == 0;
    const bool hdr_enabled = v1.advancedColorEnabled != 0 && v1.wideColorEnforced == 0;
    return DisplayHdrCapability{
        .hdr_supported = hdr_supported,
        .hdr_enabled = hdr_enabled,
    };
}

bool SetTargetHdrState(const DisplayHdrTarget& target, bool enable) {
    LUID adapter_id{};
    adapter_id.LowPart = target.adapter_luid_low;
    adapter_id.HighPart = target.adapter_luid_high;

    DisplayConfigSetHdrState v2{};
    v2.header.type = DisplayConfigSetHdrStateType;
    v2.header.size = sizeof(v2);
    v2.header.adapterId = adapter_id;
    v2.header.id = target.target_id;
    v2.value = enable ? 1U : 0U;
    const LONG v2_status = DisplayConfigSetDeviceInfo(&v2.header);
    if (v2_status == ERROR_SUCCESS) {
        return true;
    }
    if (v2_status != ERROR_NOT_SUPPORTED && v2_status != ERROR_INVALID_PARAMETER) {
        return false;
    }

    DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE v1{};
    v1.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
    v1.header.size = sizeof(v1);
    v1.header.adapterId = adapter_id;
    v1.header.id = target.target_id;
    v1.enableAdvancedColor = enable ? 1U : 0U;
    return DisplayConfigSetDeviceInfo(&v1.header) == ERROR_SUCCESS;
}

std::once_flag hdr_restore_handlers_once;
LPTOP_LEVEL_EXCEPTION_FILTER previous_exception_filter = nullptr;

void RestoreHdrAtExit() {
    DisplayHdrMonitor::Instance().ReleaseAutoHdr();
}

BOOL WINAPI RestoreHdrOnConsoleCtrl(DWORD) {
    DisplayHdrMonitor::Instance().ReleaseAutoHdr();
    return FALSE;
}

LONG WINAPI RestoreHdrOnUnhandledException(EXCEPTION_POINTERS* info) {
    DisplayHdrMonitor::Instance().ReleaseAutoHdr();
    if (previous_exception_filter != nullptr) {
        return previous_exception_filter(info);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void InstallHdrRestoreHandlers() {
    std::call_once(hdr_restore_handlers_once, [] {
        std::atexit(RestoreHdrAtExit);
        SetConsoleCtrlHandler(RestoreHdrOnConsoleCtrl, TRUE);
        previous_exception_filter = SetUnhandledExceptionFilter(RestoreHdrOnUnhandledException);
    });
}

// Nits the desktop shows SDR white at on the monitor whose GDI name is gdi_name: Windows' "SDR
// content brightness". DISPLAYCONFIG_SDR_WHITE_LEVEL counts in 1/1000 of 80 nits.
float QuerySdrWhiteLevel(const wchar_t* gdi_name) {
    UINT32 path_count{}, mode_count{};
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
        ERROR_SUCCESS) {
        return 0.0f;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        return 0.0f;
    }
    for (UINT32 i = 0; i < path_count; ++i) {
        const auto& path = paths[i];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            std::wcscmp(source.viewGdiDeviceName, gdi_name) != 0) {
            continue;
        }
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = path.targetInfo.adapterId;
        white.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) {
            return 0.0f;
        }
        return static_cast<float>(white.SDRWhiteLevel) * 80.0f / 1000.0f;
    }
    return 0.0f;
}

// Reads the monitor showing window through factory, which must be current.
std::optional<DisplayHdrInfo> QueryDisplayHdr(IDXGIFactory1* factory, HWND window) {
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
    if (monitor == nullptr) {
        return std::nullopt;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 desc{};
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc)) ||
                desc.Monitor != monitor) {
                continue;
            }
            // MaxLuminance comes from the display's current colour profile where it has one (a
            // Windows HDR Calibration profile), else from its EDID/DisplayID.
            return DisplayHdrInfo{
                .hdr_enabled = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020,
                .max_luminance = desc.MaxLuminance,
                .sdr_white_level = QuerySdrWhiteLevel(desc.DeviceName),
            };
        }
    }
    return std::nullopt;
}

} // Anonymous namespace

std::optional<DisplayHdrInfo> QueryDisplayHdr(void* window) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (window == nullptr || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return std::nullopt;
    }
    return QueryDisplayHdr(factory.Get(), static_cast<HWND>(window));
}

void DisplayHdrMonitor::Watch(void* new_window) {
    if (new_window == nullptr || window.exchange(new_window) == new_window) {
        return;
    }
    Update(QueryDisplayHdr(new_window));
    if (!thread.joinable()) {
        thread = std::jthread([this](std::stop_token stop) { Run(stop); });
    }
}

void DisplayHdrMonitor::Run(std::stop_token stop) {
    std::mutex wait_mutex;
    std::condition_variable_any wake;
    while (!stop.stop_requested()) {
        {
            std::unique_lock lock{wait_mutex};
            wake.wait_for(lock, stop, std::chrono::milliseconds{500}, [] { return false; });
        }
        if (stop.stop_requested()) {
            break;
        }
        // A factory kept between reads outlived the module holding its vtable once emulation
        // stopped, and IsCurrent crashed.
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            continue;
        }
        Update(QueryDisplayHdr(factory.Get(), static_cast<HWND>(window.load())));
    }
}
#else
std::optional<DisplayHdrInfo> QueryDisplayHdr(void*) {
    return std::nullopt;
}

void DisplayHdrMonitor::Watch(void*) {}

void DisplayHdrMonitor::Run(std::stop_token) {}
#endif

DisplayHdrSwitchBackend NativeDisplayHdrSwitchBackend() {
#ifdef _WIN32
    return DisplayHdrSwitchBackend{
        .resolve_target = ResolveTargetForWindow,
        .query_state = QueryTargetHdrCapability,
        .set_state = SetTargetHdrState,
    };
#else
    return DisplayHdrSwitchBackend{
        .resolve_target = [](void*) -> std::optional<DisplayHdrTarget> { return std::nullopt; },
        .query_state = [](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return std::nullopt;
        },
        .set_state = [](const DisplayHdrTarget&, bool) { return false; },
    };
#endif
}

bool WriteHdrRestoreMarker(const std::filesystem::path& path, const DisplayHdrTarget& target) {
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::out | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    out << target.adapter_luid_low << ' ' << target.adapter_luid_high << ' ' << target.target_id
        << '\n';
    out.flush();
    return out.good();
}

std::optional<DisplayHdrTarget> ReadHdrRestoreMarker(const std::filesystem::path& path) {
    if (path.empty()) {
        return std::nullopt;
    }
    std::ifstream in(path);
    if (!in.is_open()) {
        return std::nullopt;
    }
    DisplayHdrTarget target{};
    if (!(in >> target.adapter_luid_low >> target.adapter_luid_high >> target.target_id)) {
        return std::nullopt;
    }
    return target;
}

void RemoveHdrRestoreMarker(const std::filesystem::path& path) {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

WindowsHdrSwitchController::WindowsHdrSwitchController(DisplayHdrSwitchBackend backend_)
    : backend{std::move(backend_)} {}

bool WindowsHdrSwitchController::Acquire(void* target_window, Settings::HdrMode mode,
                                         bool auto_switch_enabled,
                                         const std::filesystem::path& marker_path) {
    std::scoped_lock lock{mutex};
    if (!auto_switch_enabled || mode == Settings::HdrMode::Off || !backend.resolve_target ||
        !backend.query_state || !backend.set_state) {
        return false;
    }
    const auto target = backend.resolve_target(target_window);
    if (!target) {
        return false;
    }
    if (active_target) {
        if (*active_target == *target) {
            return true;
        }
        backend.set_state(*active_target, false);
        RemoveHdrRestoreMarker(active_marker_path);
        active_target.reset();
        active_marker_path.clear();
    }
    const auto cap = backend.query_state(*target);
    if (!cap || !cap->hdr_supported || cap->hdr_enabled) {
        return false;
    }
    if (!marker_path.empty()) {
        WriteHdrRestoreMarker(marker_path, *target);
    }
    if (!backend.set_state(*target, true)) {
        RemoveHdrRestoreMarker(marker_path);
        return false;
    }
    active_target = *target;
    active_marker_path = marker_path;
    return true;
}

bool WindowsHdrSwitchController::Release() {
    std::scoped_lock lock{mutex};
    if (!active_target) {
        return false;
    }
    const bool ok = backend.set_state && backend.set_state(*active_target, false);
    RemoveHdrRestoreMarker(active_marker_path);
    active_target.reset();
    active_marker_path.clear();
    return ok;
}

std::optional<DisplayHdrTarget> WindowsHdrSwitchController::ActiveTarget() const {
    std::scoped_lock lock{mutex};
    return active_target;
}

bool WindowsHdrSwitchController::RecoverPendingRestore(const std::filesystem::path& marker_path,
                                                       const DisplayHdrSwitchBackend& backend) {
    const auto target = ReadHdrRestoreMarker(marker_path);
    if (!target) {
        RemoveHdrRestoreMarker(marker_path);
        return false;
    }
    bool restored = false;
    if (backend.query_state && backend.set_state) {
        const auto cap = backend.query_state(*target);
        if (!cap || cap->hdr_enabled) {
            restored = backend.set_state(*target, false);
        }
    }
    RemoveHdrRestoreMarker(marker_path);
    return restored;
}

DisplayHdrMonitor::DisplayHdrMonitor() : hdr_switch{NativeDisplayHdrSwitchBackend()} {}

DisplayHdrMonitor::~DisplayHdrMonitor() {
    ReleaseAutoHdr();
}

bool DisplayHdrMonitor::AcquireAutoHdr(void* target_window, Settings::HdrMode mode,
                                       bool auto_switch,
                                       const std::filesystem::path& marker_path) {
    if (!hdr_switch.Acquire(target_window, mode, auto_switch, marker_path)) {
        return false;
    }
#ifdef _WIN32
    InstallHdrRestoreHandlers();
    // Give Windows a short window to finish the SDR->HDR mode transition so the first swapchain
    // sees DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 immediately.
    for (int attempt = 0; attempt < 10; ++attempt) {
        const auto info = QueryDisplayHdr(target_window);
        Update(info);
        if (info && info->hdr_enabled) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
#endif
    return true;
}

void DisplayHdrMonitor::ReleaseAutoHdr() {
    if (!hdr_switch.Release()) {
        return;
    }
#ifdef _WIN32
    if (void* const current_window = window.load(); current_window != nullptr) {
        Update(QueryDisplayHdr(current_window));
    }
#endif
}

bool DisplayHdrMonitor::RecoverPendingHdrRestore(const std::filesystem::path& marker_path) {
    return WindowsHdrSwitchController::RecoverPendingRestore(marker_path,
                                                             NativeDisplayHdrSwitchBackend());
}

DisplayHdrMonitor& DisplayHdrMonitor::Instance() {
    static DisplayHdrMonitor monitor;
    return monitor;
}

std::optional<DisplayHdrInfo> DisplayHdrMonitor::Current() const {
    std::scoped_lock lock{mutex};
    return current;
}

bool DisplayHdrMonitor::Update(const std::optional<DisplayHdrInfo>& info) {
    std::scoped_lock lock{mutex};
    if (info == current) {
        return false;
    }
    current = info;
    generation.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

void DisplayHdrMonitor::SetPresentingHdr(bool hdr) {
    std::scoped_lock lock{mutex};
    if (presenting_hdr.exchange(hdr, std::memory_order_acq_rel) != hdr) {
        generation.fetch_add(1, std::memory_order_acq_rel);
    }
}

HdrOutput ResolveHdrOutput(const std::optional<DisplayHdrInfo>& display, Settings::HdrMode mode,
                           u16 peak_setting, u16 reference_white_setting) {
    constexpr u32 DefaultPeak = 300; // the Switch 2 HDR calibration's starting value
    const auto nits = [](float value) { return static_cast<u32>(std::lround(value)); };
    HdrOutput output{};
    output.enabled = mode == Settings::HdrMode::On ||
                     (mode == Settings::HdrMode::Auto && display && display->hdr_enabled);
    u32 peak = peak_setting;
    if (peak == 0) {
        peak =
            display && display->max_luminance > 0.0f ? nits(display->max_luminance) : DefaultPeak;
    }
    peak = std::clamp<u32>(peak, 80, 10000);
    u32 white = reference_white_setting;
    if (white == 0 && display && display->sdr_white_level > 0.0f) {
        // The guest's paper white is the brightness its SDR-referred content (HUD, menus) takes;
        // the desktop's SDR white keeps it at the brightness of everything else on screen.
        white = nits(display->sdr_white_level);
    } else if (white == 0) {
        // Switch 2 calibration starts at ceil(peak / 1.5), clamped to 50..300 nits.
        white = std::clamp<u32>((peak * 2 + 2) / 3, 50, 300);
    }
    output.peak_luminance = static_cast<u16>(peak);
    output.reference_white = static_cast<u16>(std::min(white, peak));
    return output;
}

HdrOutput ResolveGuestHdrOutput(const std::optional<DisplayHdrInfo>& display,
                                Settings::HdrMode mode, u16 peak_setting,
                                u16 reference_white_setting, bool presenting_hdr) {
    HdrOutput output = ResolveHdrOutput(display, mode, peak_setting, reference_white_setting);
    output.enabled = output.enabled && presenting_hdr;
    return output;
}

} // namespace Common
