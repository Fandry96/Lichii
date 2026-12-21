// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>

#include "common/display_hdr.h"

#ifdef _WIN32
#include <cwchar>
#include <vector>

#include <windows.h>

#include <dxgi1_6.h>
#include <wrl/client.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace Common {

namespace {

bool CommitFileContents(const std::filesystem::path& path, std::string_view content) {
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return false;
        }
    }
    static std::atomic<u64> temp_seq{0};
    const u64 seq = temp_seq.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    const u64 pid = static_cast<u64>(GetCurrentProcessId());
#else
    const u64 pid = static_cast<u64>(::getpid());
#endif
    std::filesystem::path tmp = path;
    tmp += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);

#ifdef _WIN32
    HANDLE handle = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::size_t written_total = 0;
    bool ok = true;
    while (written_total < content.size()) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(content.size() - written_total, 0x7fffffffU));
        DWORD written = 0;
        if (!WriteFile(handle, content.data() + written_total, chunk, &written, nullptr) ||
            written == 0) {
            ok = false;
            break;
        }
        written_total += written;
    }
    if (ok && !FlushFileBuffers(handle)) {
        ok = false;
    }
    if (!CloseHandle(handle)) {
        ok = false;
    }
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(),
                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
#else
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return false;
    }
    std::size_t written_total = 0;
    bool ok = true;
    while (written_total < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written_total, content.size() - written_total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ok = false;
            break;
        }
        if (n == 0) {
            ok = false;
            break;
        }
        written_total += static_cast<std::size_t>(n);
    }
    if (ok && ::fsync(fd) != 0) {
        ok = false;
    }
    if (::close(fd) != 0) {
        ok = false;
    }
    if (!ok) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#endif
}

std::string SanitizeSingleLine(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        if (ch != '\r' && ch != '\n') {
            out.push_back(ch);
        }
    }
    return out;
}

class MarkerFileLock {
public:
    MarkerFileLock(const std::filesystem::path& marker_path, bool blocking) {
        if (marker_path.empty()) {
            return;
        }
        std::error_code ec;
        if (marker_path.has_parent_path()) {
            std::filesystem::create_directories(marker_path.parent_path(), ec);
            if (ec) {
                return;
            }
        }
        std::filesystem::path lock_path = marker_path;
        lock_path += ".lock";
#ifdef _WIN32
        handle = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return;
        }
        OVERLAPPED ov{};
        const DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | (blocking ? 0U : LOCKFILE_FAIL_IMMEDIATELY);
        if (LockFileEx(handle, flags, 0, MAXDWORD, MAXDWORD, &ov) != FALSE) {
            locked = true;
        } else {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
#else
        fd = ::open(lock_path.c_str(), O_RDWR | O_CREAT, 0644);
        if (fd < 0) {
            return;
        }
        const int op = LOCK_EX | (blocking ? 0 : LOCK_NB);
        int rc = -1;
        do {
            rc = ::flock(fd, op);
        } while (rc != 0 && errno == EINTR && blocking);
        if (rc == 0) {
            locked = true;
        } else {
            ::close(fd);
            fd = -1;
        }
#endif
    }

    ~MarkerFileLock() {
#ifdef _WIN32
        if (locked && handle != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &ov);
        }
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
#else
        if (fd >= 0) {
            ::close(fd);
        }
#endif
    }

    MarkerFileLock(const MarkerFileLock&) = delete;
    MarkerFileLock& operator=(const MarkerFileLock&) = delete;

    [[nodiscard]] bool Locked() const {
        return locked;
    }

private:
#ifdef _WIN32
    HANDLE handle{INVALID_HANDLE_VALUE};
#else
    int fd{-1};
#endif
    bool locked{false};
};

u64 Fnv1a64(std::string_view input) {
    u64 hash = 14695981039346656037ULL;
    for (const char ch : input) {
        hash ^= static_cast<u8>(ch);
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::filesystem::path MarkerDirectory(const std::filesystem::path& marker_path) {
    return marker_path.has_parent_path() ? marker_path.parent_path() : std::filesystem::path{"."};
}

std::filesystem::path CompanionMarkerPath(const std::filesystem::path& marker_path,
                                            std::string_view monitor_device_path) {
    std::ostringstream oss;
    oss << "hdr_restore_" << std::hex << std::setw(16) << std::setfill('0')
        << Fnv1a64(monitor_device_path) << ".txt";
    return MarkerDirectory(marker_path) / oss.str();
}

bool IsAsciiHexDigit(char8_t ch) {
    return (ch >= u8'0' && ch <= u8'9') || (ch >= u8'a' && ch <= u8'f') ||
           (ch >= u8'A' && ch <= u8'F');
}

bool IsCompanionMarkerFilename(const std::filesystem::path& filename) {
    const std::u8string name = filename.u8string();
    constexpr std::u8string_view prefix = u8"hdr_restore_";
    constexpr std::u8string_view suffix = u8".txt";
    constexpr std::size_t hex_len = 16;
    if (name.size() != prefix.size() + hex_len + suffix.size() || !name.starts_with(prefix) ||
        !name.ends_with(suffix)) {
        return false;
    }
    const std::u8string_view hex_part{name.data() + prefix.size(), hex_len};
    return std::all_of(hex_part.begin(), hex_part.end(), IsAsciiHexDigit);
}

enum class TargetLookupStatus {
    Found,
    Disconnected,
    Ambiguous,
    Unavailable,
};

struct TargetLookupResult {
    TargetLookupStatus status{TargetLookupStatus::Unavailable};
    std::optional<DisplayHdrTarget> target;
};

TargetLookupResult FindConnectedTargetByDevicePath(const DisplayHdrSwitchBackend& backend,
                                                   std::string_view monitor_device_path) {
    if (!backend.enumerate_targets) {
        return {TargetLookupStatus::Unavailable, std::nullopt};
    }
    std::optional<DisplayHdrTarget> found;
    for (const auto& candidate : backend.enumerate_targets()) {
        if (candidate.monitor_device_path == monitor_device_path) {
            if (found) {
                return {TargetLookupStatus::Ambiguous, std::nullopt};
            }
            found = candidate;
        }
    }
    if (!found) {
        return {TargetLookupStatus::Disconnected, std::nullopt};
    }
    return {TargetLookupStatus::Found, std::move(found)};
}

enum class MarkerRecoveryOutcome {
    RestoredToSdr,
    ClearedAlreadySdr,
    LiveOwner,
    Disconnected,
    Failed,
};

MarkerRecoveryOutcome RecoverSingleMarkerWithLockHeld(
    const std::filesystem::path& marker_path, const DisplayHdrSwitchBackend& backend,
    bool require_liveness_check, std::optional<HdrRestoreRecord>* out_dead_record = nullptr) {
    const auto parsed = ReadHdrRestoreMarkerState(marker_path);
    if (parsed.status == HdrRestoreMarkerStatus::MissingOrCompleted) {
        return MarkerRecoveryOutcome::ClearedAlreadySdr;
    }
    if (parsed.status == HdrRestoreMarkerStatus::IoError) {
        return MarkerRecoveryOutcome::Failed;
    }
    if (parsed.status == HdrRestoreMarkerStatus::Malformed || !parsed.record) {
        InvalidateAndRemoveHdrRestoreMarker(marker_path);
        return MarkerRecoveryOutcome::ClearedAlreadySdr;
    }
    const HdrRestoreRecord& record = *parsed.record;
    if (require_liveness_check && !backend.is_process_alive) {
        return MarkerRecoveryOutcome::LiveOwner;
    }
    if (record.owner_pid != 0 && backend.is_process_alive &&
        backend.is_process_alive(record.owner_pid, record.owner_start_time)) {
        return MarkerRecoveryOutcome::LiveOwner;
    }
    if (out_dead_record != nullptr) {
        *out_dead_record = record;
    }

    DisplayHdrTarget resolved = record.target;
    if (!record.target.monitor_device_path.empty()) {
        const auto lookup =
            FindConnectedTargetByDevicePath(backend, record.target.monitor_device_path);
        if (lookup.status == TargetLookupStatus::Disconnected) {
            return MarkerRecoveryOutcome::Disconnected;
        }
        if (lookup.status != TargetLookupStatus::Found || !lookup.target) {
            return MarkerRecoveryOutcome::Failed;
        }
        resolved = *lookup.target;
    }

    if (!backend.query_state || !backend.set_state) {
        return MarkerRecoveryOutcome::Failed;
    }
    const auto cap = backend.query_state(resolved);
    if (!cap) {
        return MarkerRecoveryOutcome::Failed;
    }
    if (!cap->hdr_enabled) {
        if (!InvalidateAndRemoveHdrRestoreMarker(marker_path)) {
            return MarkerRecoveryOutcome::Failed;
        }
        return MarkerRecoveryOutcome::ClearedAlreadySdr;
    }
    if (!backend.set_state(resolved, false)) {
        return MarkerRecoveryOutcome::Failed;
    }
    if (!InvalidateAndRemoveHdrRestoreMarker(marker_path)) {
        return MarkerRecoveryOutcome::Failed;
    }
    return MarkerRecoveryOutcome::RestoredToSdr;
}

void TryRemoveMarkerLockFile(const std::filesystem::path& marker_path) {
    if (marker_path.empty()) {
        return;
    }
    std::error_code ec;
    if (std::filesystem::exists(marker_path, ec) || ec) {
        return;
    }
    std::filesystem::path lock_path = marker_path;
    lock_path += ".lock";
    std::filesystem::remove(lock_path, ec);
}

} // Anonymous namespace

u64 EstimateSystemBootFileTime(u64 now_filetime_100ns, u64 uptime_ms) noexcept {
    constexpr u64 HnsPerMs = 10000ULL;
    if (uptime_ms > std::numeric_limits<u64>::max() / HnsPerMs) {
        return 0;
    }
    const u64 uptime_100ns = uptime_ms * HnsPerMs;
    return now_filetime_100ns > uptime_100ns ? (now_filetime_100ns - uptime_100ns) : 0;
}

bool IsOwnerAliveOnAccessDenied(u64 owner_start_time, u64 system_boot_filetime_100ns) noexcept {
    if (owner_start_time != 0 && system_boot_filetime_100ns != 0 &&
        owner_start_time < system_boot_filetime_100ns) {
        return false;
    }
    return true;
}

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

std::string WideToUtf8(const wchar_t* wide) {
    if (wide == nullptr || wide[0] == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(needed - 1), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8.data(), needed, nullptr, nullptr) <= 0) {
        return {};
    }
    return utf8;
}

DisplayHdrTarget BuildTargetFromPath(const DISPLAYCONFIG_PATH_INFO& path) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME target_name{};
    target_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target_name.header.size = sizeof(target_name);
    target_name.header.adapterId = path.targetInfo.adapterId;
    target_name.header.id = path.targetInfo.id;
    std::string device_path;
    if (DisplayConfigGetDeviceInfo(&target_name.header) == ERROR_SUCCESS) {
        device_path = SanitizeSingleLine(WideToUtf8(target_name.monitorDevicePath));
    }
    return DisplayHdrTarget{
        .adapter_luid_low = static_cast<u32>(path.targetInfo.adapterId.LowPart),
        .adapter_luid_high = static_cast<s32>(path.targetInfo.adapterId.HighPart),
        .target_id = static_cast<u32>(path.targetInfo.id),
        .monitor_device_path = std::move(device_path),
    };
}

bool QueryActivePaths(std::vector<DISPLAYCONFIG_PATH_INFO>& paths) {
    UINT32 path_count{}, mode_count{};
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) !=
        ERROR_SUCCESS) {
        return false;
    }
    paths.resize(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count,
                           modes.data(), nullptr) != ERROR_SUCCESS) {
        return false;
    }
    paths.resize(path_count);
    return true;
}

std::optional<DisplayHdrTarget> ResolveTargetForMonitor(HMONITOR monitor) {
    if (monitor == nullptr) {
        return std::nullopt;
    }
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return std::nullopt;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    if (!QueryActivePaths(paths)) {
        return std::nullopt;
    }
    std::optional<DisplayHdrTarget> matched;
    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = path.sourceInfo.adapterId;
        source.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) {
            continue;
        }
        if (matched) {
            // Multiple active targets share this source GDI name (clone topology); skip auto-HDR
            // rather than toggling an arbitrary cloned output.
            return std::nullopt;
        }
        matched = BuildTargetFromPath(path);
    }
    return matched;
}

std::optional<DisplayHdrTarget> ResolveTargetForWindow(void* window) {
    if (window == nullptr) {
        return std::nullopt;
    }
    const HMONITOR monitor = MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONULL);
    return ResolveTargetForMonitor(monitor);
}

std::vector<DisplayHdrTarget> EnumerateActiveTargets() {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    if (!QueryActivePaths(paths)) {
        return {};
    }
    std::vector<DisplayHdrTarget> result;
    result.reserve(paths.size());
    for (const auto& path : paths) {
        result.push_back(BuildTargetFromPath(path));
    }
    return result;
}

u64 FileTimeToU64(const FILETIME& ft) {
    return (u64{ft.dwHighDateTime} << 32) | u64{ft.dwLowDateTime};
}

std::pair<u64, u64> CurrentProcessIdentity() {
    const u64 pid = static_cast<u64>(GetCurrentProcessId());
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) {
        return {pid, 0};
    }
    return {pid, FileTimeToU64(created)};
}

u64 CurrentSystemBootFileTime() noexcept {
    FILETIME now_ft{};
    GetSystemTimeAsFileTime(&now_ft);
    return EstimateSystemBootFileTime(FileTimeToU64(now_ft), GetTickCount64());
}

bool IsProcessAlive(u64 pid, u64 start_time) {
    if (pid == 0 || pid > std::numeric_limits<DWORD>::max()) {
        return false;
    }
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        if (GetLastError() != ERROR_ACCESS_DENIED) {
            return false;
        }
        return IsOwnerAliveOnAccessDenied(start_time, CurrentSystemBootFileTime());
    }
    DWORD exit_code = 0;
    const bool got_exit = GetExitCodeProcess(process, &exit_code) != FALSE;
    FILETIME created{}, exited{}, kernel{}, user{};
    const bool got_times = GetProcessTimes(process, &created, &exited, &kernel, &user) != FALSE;
    CloseHandle(process);
    if (!got_exit || exit_code != STILL_ACTIVE) {
        return false;
    }
    if (start_time != 0) {
        return got_times && FileTimeToU64(created) == start_time;
    }
    return true;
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

bool SetTargetAdvancedColorEnabled(u32 adapter_luid_low, s32 adapter_luid_high, u32 target_id,
                                   bool enable) noexcept {
    LUID adapter_id{};
    adapter_id.LowPart = adapter_luid_low;
    adapter_id.HighPart = adapter_luid_high;

    DisplayConfigSetHdrState v2{};
    v2.header.type = DisplayConfigSetHdrStateType;
    v2.header.size = sizeof(v2);
    v2.header.adapterId = adapter_id;
    v2.header.id = target_id;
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
    v1.header.id = target_id;
    v1.enableAdvancedColor = enable ? 1U : 0U;
    return DisplayConfigSetDeviceInfo(&v1.header) == ERROR_SUCCESS;
}

bool SetTargetHdrState(const DisplayHdrTarget& target, bool enable) {
    return SetTargetAdvancedColorEnabled(target.adapter_luid_low, target.adapter_luid_high,
                                         target.target_id, enable);
}

bool CrashRestoreTargetSdr(u32 adapter_luid_low, s32 adapter_luid_high, u32 target_id,
                           void*) noexcept {
    return SetTargetAdvancedColorEnabled(adapter_luid_low, adapter_luid_high, target_id, false);
}

std::once_flag hdr_restore_handlers_once;
std::atomic<DisplayHdrMonitor*> g_crash_restore_monitor{nullptr};
LPTOP_LEVEL_EXCEPTION_FILTER previous_exception_filter = nullptr;

void RestoreHdrAtExit() {
    if (auto* const monitor = g_crash_restore_monitor.load(std::memory_order_acquire)) {
        monitor->ReleaseAutoHdrWithoutSample();
    }
}

BOOL WINAPI RestoreHdrOnConsoleCtrl(DWORD) {
    if (auto* const monitor = g_crash_restore_monitor.load(std::memory_order_acquire)) {
        monitor->TryReleaseAutoHdr();
    }
    return FALSE;
}

LONG WINAPI RestoreHdrOnUnhandledException(EXCEPTION_POINTERS* info) {
    if (auto* const monitor = g_crash_restore_monitor.load(std::memory_order_acquire)) {
        monitor->TryReleaseAutoHdr();
    }
    if (previous_exception_filter != nullptr) {
        return previous_exception_filter(info);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void InstallHdrRestoreHandlers(DisplayHdrMonitor* monitor) {
    g_crash_restore_monitor.store(monitor, std::memory_order_release);
    std::call_once(hdr_restore_handlers_once, [] {
        std::atexit(RestoreHdrAtExit);
        SetConsoleCtrlHandler(RestoreHdrOnConsoleCtrl, TRUE);
        previous_exception_filter = SetUnhandledExceptionFilter(RestoreHdrOnUnhandledException);
    });
}

// Nits the desktop shows SDR white at on the monitor whose GDI name is gdi_name: Windows' "SDR
// content brightness". DISPLAYCONFIG_SDR_WHITE_LEVEL counts in 1/1000 of 80 nits.
float QuerySdrWhiteLevel(const wchar_t* gdi_name) {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    if (!QueryActivePaths(paths)) {
        return 0.0f;
    }
    for (const auto& path : paths) {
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

// Reads the monitor through factory, which must be current.
std::optional<DisplayHdrInfo> QueryDisplayHdrForMonitor(IDXGIFactory1* factory, HMONITOR monitor) {
    if (factory == nullptr || monitor == nullptr) {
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

std::pair<std::optional<DisplayHdrInfo>, std::optional<DisplayHdrTarget>> SampleWindowDisplay(
    IDXGIFactory1* factory, HWND window) {
    if (window == nullptr) {
        return {};
    }
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
    if (monitor == nullptr) {
        return {};
    }
    return {QueryDisplayHdrForMonitor(factory, monitor), ResolveTargetForMonitor(monitor)};
}

std::pair<std::optional<DisplayHdrInfo>, std::optional<DisplayHdrTarget>> SampleWindowDisplay(
    void* window) {
    if (window == nullptr) {
        return {};
    }
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    IDXGIFactory1* factory_ptr = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        factory_ptr = factory.Get();
    }
    return SampleWindowDisplay(factory_ptr, static_cast<HWND>(window));
}

} // Anonymous namespace

std::optional<DisplayHdrInfo> QueryDisplayHdr(void* window) {
    return SampleWindowDisplay(window).first;
}

void DisplayHdrMonitor::Watch(void* new_window) {
    if (new_window == nullptr || window.exchange(new_window) == new_window) {
        return;
    }
    const auto [info, target] = SampleWindowDisplay(new_window);
    Update(info, target);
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
        const u64 gen_before = generation.load(std::memory_order_acquire);
        // A factory kept between reads outlived the module holding its vtable once emulation
        // stopped, and IsCurrent crashed.
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            continue;
        }
        auto* const current_window = static_cast<HWND>(window.load());
        const auto [info, target] = SampleWindowDisplay(factory.Get(), current_window);
        UpdateIfUnchanged(gen_before, info, target);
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
        .enumerate_targets = EnumerateActiveTargets,
        .query_state = QueryTargetHdrCapability,
        .set_state = SetTargetHdrState,
        .current_process_identity = CurrentProcessIdentity,
        .is_process_alive = IsProcessAlive,
        .crash_set_sdr = CrashRestoreTargetSdr,
        .crash_user_data = nullptr,
    };
#else
    return DisplayHdrSwitchBackend{
        .resolve_target = [](void*) -> std::optional<DisplayHdrTarget> { return std::nullopt; },
        .enumerate_targets = []() -> std::vector<DisplayHdrTarget> { return {}; },
        .query_state = [](const DisplayHdrTarget&) -> std::optional<DisplayHdrCapability> {
            return std::nullopt;
        },
        .set_state = [](const DisplayHdrTarget&, bool) { return false; },
        .current_process_identity = []() -> std::pair<u64, u64> { return {0, 0}; },
        .is_process_alive = [](u64, u64) { return false; },
    };
#endif
}

bool WriteHdrRestoreMarker(const std::filesystem::path& path, const HdrRestoreRecord& record) {
    std::ostringstream oss;
    oss << "v2\n"
        << record.owner_pid << ' ' << record.owner_start_time << ' '
        << record.target.adapter_luid_low << ' ' << record.target.adapter_luid_high << ' '
        << record.target.target_id << '\n'
        << SanitizeSingleLine(record.target.monitor_device_path) << '\n';
    return CommitFileContents(path, oss.str());
}

HdrRestoreMarkerRead ReadHdrRestoreMarkerState(const std::filesystem::path& path) {
    if (path.empty()) {
        return {};
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (ec) {
        return {HdrRestoreMarkerStatus::IoError, std::nullopt};
    }
    if (!exists) {
        return {};
    }
    if (std::filesystem::is_directory(path, ec) || ec) {
        return {HdrRestoreMarkerStatus::IoError, std::nullopt};
    }
    std::ifstream in(path);
    if (!in.is_open()) {
        std::error_code exists_ec;
        const bool still_exists = std::filesystem::exists(path, exists_ec);
        if (!exists_ec && !still_exists) {
            return {};
        }
        return {HdrRestoreMarkerStatus::IoError, std::nullopt};
    }
    std::string line1;
    if (!std::getline(in, line1)) {
        if (in.bad() || !in.eof()) {
            return {HdrRestoreMarkerStatus::IoError, std::nullopt};
        }
        return {HdrRestoreMarkerStatus::Malformed, std::nullopt};
    }
    if (!line1.empty() && line1.back() == '\r') {
        line1.pop_back();
    }
    if (line1 == "completed") {
        return {};
    }
    if (line1 == "v2") {
        std::string line2;
        if (!std::getline(in, line2)) {
            if (in.bad()) {
                return {HdrRestoreMarkerStatus::IoError, std::nullopt};
            }
            return {HdrRestoreMarkerStatus::Malformed, std::nullopt};
        }
        std::istringstream iss(line2);
        HdrRestoreRecord record{};
        std::string extra;
        if (!(iss >> record.owner_pid >> record.owner_start_time >>
              record.target.adapter_luid_low >> record.target.adapter_luid_high >>
              record.target.target_id) ||
            (iss >> extra)) {
            return {HdrRestoreMarkerStatus::Malformed, std::nullopt};
        }
        std::string line3;
        if (std::getline(in, line3)) {
            if (!line3.empty() && line3.back() == '\r') {
                line3.pop_back();
            }
            record.target.monitor_device_path = SanitizeSingleLine(line3);
        }
        return {HdrRestoreMarkerStatus::Valid, std::move(record)};
    }

    // Legacy v1 single-line format: <luid_low> <luid_high> <target_id>
    std::istringstream iss(line1);
    HdrRestoreRecord legacy{};
    std::string extra;
    if ((iss >> legacy.target.adapter_luid_low >> legacy.target.adapter_luid_high >>
         legacy.target.target_id) &&
        !(iss >> extra)) {
        return {HdrRestoreMarkerStatus::Valid, std::move(legacy)};
    }
    return {HdrRestoreMarkerStatus::Malformed, std::nullopt};
}

std::optional<HdrRestoreRecord> ReadHdrRestoreMarker(const std::filesystem::path& path) {
    return ReadHdrRestoreMarkerState(path).record;
}

bool InvalidateAndRemoveHdrRestoreMarker(const std::filesystem::path& path) {
    if (path.empty()) {
        return true;
    }
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return !ec;
    }
    if (!CommitFileContents(path, "completed\n")) {
        return false;
    }
    std::filesystem::remove(path, ec);
    return true;
}

WindowsHdrSwitchController::WindowsHdrSwitchController(DisplayHdrSwitchBackend backend_)
    : backend{std::move(backend_)} {
    static_assert(std::atomic<CrashTargetState>::is_always_lock_free);
    static_assert(std::atomic<u32>::is_always_lock_free);
    static_assert(std::atomic<s32>::is_always_lock_free);
}

void WindowsHdrSwitchController::ArmCrashTarget(const DisplayHdrTarget& target) noexcept {
    crash_target_state.store(CrashTargetState::Updating, std::memory_order_release);
    crash_adapter_luid_low.store(target.adapter_luid_low, std::memory_order_relaxed);
    crash_adapter_luid_high.store(target.adapter_luid_high, std::memory_order_relaxed);
    crash_target_id.store(target.target_id, std::memory_order_relaxed);
    crash_target_state.store(CrashTargetState::Armed, std::memory_order_release);
}

void WindowsHdrSwitchController::DisarmCrashTarget() noexcept {
    crash_target_state.store(CrashTargetState::Disarmed, std::memory_order_release);
}

bool WindowsHdrSwitchController::ReleaseLocked() {
    if (!active_target) {
        DisarmCrashTarget();
        return false;
    }
    if (!sdr_restored) {
        DisplayHdrTarget release_target = *active_target;
        if (backend.enumerate_targets && !active_target->monitor_device_path.empty()) {
            const auto lookup =
                FindConnectedTargetByDevicePath(backend, active_target->monitor_device_path);
            if (lookup.status != TargetLookupStatus::Found || !lookup.target) {
                return false;
            }
            release_target = *lookup.target;
        }
        bool sdr_confirmed = backend.set_state && backend.set_state(release_target, false);
        if (!sdr_confirmed && backend.query_state) {
            if (const auto cap = backend.query_state(release_target);
                cap && !cap->hdr_enabled) {
                sdr_confirmed = true;
            }
        }
        if (!sdr_confirmed) {
            return false;
        }
        DisarmCrashTarget();
        active_target = release_target;
        sdr_restored = true;
    }
    const std::filesystem::path marker_to_clean = active_marker_path;
    {
        MarkerFileLock file_lock{marker_to_clean, true};
        if (!file_lock.Locked()) {
            return false;
        }
        const auto current_marker = ReadHdrRestoreMarkerState(marker_to_clean);
        if (current_marker.status == HdrRestoreMarkerStatus::IoError) {
            return false;
        }
        if (current_marker.status == HdrRestoreMarkerStatus::Valid && current_marker.record &&
            active_record && *current_marker.record != *active_record) {
            DisarmCrashTarget();
            active_target.reset();
            active_record.reset();
            active_marker_path.clear();
            sdr_restored = false;
            return true;
        }
        if (!InvalidateAndRemoveHdrRestoreMarker(marker_to_clean)) {
            return false;
        }
    }
    TryRemoveMarkerLockFile(marker_to_clean);
    DisarmCrashTarget();
    active_target.reset();
    active_record.reset();
    active_marker_path.clear();
    sdr_restored = false;
    return true;
}

bool WindowsHdrSwitchController::Acquire(void* target_window, Settings::HdrMode mode,
                                         bool auto_switch_enabled,
                                         const std::filesystem::path& marker_path) {
    std::scoped_lock lock{mutex};
    if (!auto_switch_enabled || mode == Settings::HdrMode::Off) {
        if (active_target) {
            ReleaseLocked();
        }
        return false;
    }
    if (!backend.resolve_target || !backend.query_state || !backend.set_state) {
        return false;
    }
    auto target = backend.resolve_target(target_window);
    if (!target) {
        if (active_target) {
            ReleaseLocked();
        }
        return false;
    }
    if (active_target) {
        if (*active_target == *target && !sdr_restored) {
            return true;
        }
        if (!ReleaseLocked()) {
            return false;
        }
    }
    if (marker_path.empty()) {
        return false;
    }
    MarkerFileLock file_lock{marker_path, true};
    if (!file_lock.Locked()) {
        return false;
    }
    std::optional<HdrRestoreRecord> dead_record;
    const auto primary_recovery =
        RecoverSingleMarkerWithLockHeld(marker_path, backend, true, &dead_record);
    if (primary_recovery == MarkerRecoveryOutcome::Disconnected) {
        if (!dead_record || dead_record->target.monitor_device_path.empty() ||
            dead_record->target.monitor_device_path == target->monitor_device_path) {
            return false;
        }
        const auto target_cap = backend.query_state(*target);
        if (!target_cap || !target_cap->hdr_supported || target_cap->hdr_enabled) {
            return false;
        }
        const auto companion_path =
            CompanionMarkerPath(marker_path, dead_record->target.monitor_device_path);
        if (companion_path == marker_path) {
            return false;
        }
        MarkerFileLock companion_lock{companion_path, true};
        if (!companion_lock.Locked()) {
            return false;
        }
        const auto existing_companion = ReadHdrRestoreMarkerState(companion_path);
        if (existing_companion.status == HdrRestoreMarkerStatus::IoError) {
            return false;
        }
        if (existing_companion.status == HdrRestoreMarkerStatus::Valid &&
            existing_companion.record && existing_companion.record->owner_pid != 0 &&
            backend.is_process_alive &&
            backend.is_process_alive(existing_companion.record->owner_pid,
                                     existing_companion.record->owner_start_time)) {
            return false;
        }
        if (!WriteHdrRestoreMarker(companion_path, *dead_record)) {
            return false;
        }
    } else if (primary_recovery != MarkerRecoveryOutcome::RestoredToSdr &&
               primary_recovery != MarkerRecoveryOutcome::ClearedAlreadySdr) {
        return false;
    }

    target = backend.resolve_target(target_window);
    if (!target) {
        if (active_target) {
            ReleaseLocked();
        }
        return false;
    }

    if (!target->monitor_device_path.empty()) {
        const auto self_companion = CompanionMarkerPath(marker_path, target->monitor_device_path);
        std::error_code ec;
        if (self_companion != marker_path && std::filesystem::exists(self_companion, ec) && !ec) {
            {
                MarkerFileLock self_companion_lock{self_companion, true};
                if (!self_companion_lock.Locked()) {
                    return false;
                }
                const auto companion_recovery =
                    RecoverSingleMarkerWithLockHeld(self_companion, backend, true);
                if (companion_recovery != MarkerRecoveryOutcome::RestoredToSdr &&
                    companion_recovery != MarkerRecoveryOutcome::ClearedAlreadySdr) {
                    return false;
                }
            }
            TryRemoveMarkerLockFile(self_companion);
            target = backend.resolve_target(target_window);
            if (!target) {
                if (active_target) {
                    ReleaseLocked();
                }
                return false;
            }
        }
    }

    const auto cap = backend.query_state(*target);
    if (!cap || !cap->hdr_supported || cap->hdr_enabled) {
        return false;
    }
    HdrRestoreRecord record{.target = *target};
    if (backend.current_process_identity) {
        const auto [pid, start_time] = backend.current_process_identity();
        record.owner_pid = pid;
        record.owner_start_time = start_time;
    }
    if (!WriteHdrRestoreMarker(marker_path, record)) {
        return false;
    }
    ArmCrashTarget(*target);
    if (!backend.set_state(*target, true)) {
        DisarmCrashTarget();
        const auto after_fail = ReadHdrRestoreMarkerState(marker_path);
        if (after_fail.status == HdrRestoreMarkerStatus::Malformed ||
            (after_fail.status == HdrRestoreMarkerStatus::Valid && after_fail.record &&
             *after_fail.record == record)) {
            InvalidateAndRemoveHdrRestoreMarker(marker_path);
        }
        return false;
    }
    active_target = *target;
    active_record = record;
    active_marker_path = marker_path;
    sdr_restored = false;
    return true;
}

bool WindowsHdrSwitchController::Release() {
    std::scoped_lock lock{mutex};
    return ReleaseLocked();
}

bool WindowsHdrSwitchController::TryRelease() noexcept {
    if (backend.crash_set_sdr == nullptr) {
        return false;
    }
    CrashTargetState expected = CrashTargetState::Armed;
    if (!crash_target_state.compare_exchange_strong(expected, CrashTargetState::Disarmed,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
        return false;
    }
    const u32 luid_low = crash_adapter_luid_low.load(std::memory_order_relaxed);
    const s32 luid_high = crash_adapter_luid_high.load(std::memory_order_relaxed);
    const u32 target_id = crash_target_id.load(std::memory_order_relaxed);
    if (!backend.crash_set_sdr(luid_low, luid_high, target_id, backend.crash_user_data)) {
        CrashTargetState disarmed = CrashTargetState::Disarmed;
        crash_target_state.compare_exchange_strong(disarmed, CrashTargetState::Armed,
                                                   std::memory_order_release,
                                                   std::memory_order_relaxed);
        return false;
    }
    return true;
}

std::optional<DisplayHdrTarget> WindowsHdrSwitchController::ActiveTarget() const {
    std::scoped_lock lock{mutex};
    return active_target;
}

bool WindowsHdrSwitchController::HasSwitchedHdrActive() const {
    std::scoped_lock lock{mutex};
    return active_target.has_value() && !sdr_restored;
}

bool WindowsHdrSwitchController::RecoverPendingRestore(
    const std::filesystem::path& marker_path, const DisplayHdrSwitchBackend& recovery_backend) {
    if (marker_path.empty()) {
        return false;
    }
    bool restored_any = false;
    std::error_code marker_ec;
    const bool primary_exists = std::filesystem::exists(marker_path, marker_ec);
    if (primary_exists && !marker_ec && !std::filesystem::is_directory(marker_path, marker_ec) &&
        !marker_ec) {
        {
            MarkerFileLock file_lock{marker_path, true};
            if (file_lock.Locked() &&
                RecoverSingleMarkerWithLockHeld(marker_path, recovery_backend, false) ==
                    MarkerRecoveryOutcome::RestoredToSdr) {
                restored_any = true;
            }
        }
        TryRemoveMarkerLockFile(marker_path);
    }

    const auto dir = MarkerDirectory(marker_path);
    std::error_code dir_ec;
    if (!std::filesystem::exists(dir, dir_ec) || dir_ec ||
        !std::filesystem::is_directory(dir, dir_ec) || dir_ec) {
        return restored_any;
    }
    std::vector<std::filesystem::path> companion_paths;
    const auto marker_filename = marker_path.filename();
    for (std::filesystem::directory_iterator it(dir, dir_ec), end; !dir_ec && it != end;
         it.increment(dir_ec)) {
        std::error_code entry_ec;
        if (!it->is_regular_file(entry_ec) || entry_ec) {
            continue;
        }
        const auto filename = it->path().filename();
        if (filename == marker_filename || !IsCompanionMarkerFilename(filename)) {
            continue;
        }
        companion_paths.push_back(it->path());
    }
    std::sort(companion_paths.begin(), companion_paths.end());
    for (const auto& companion_path : companion_paths) {
        {
            MarkerFileLock companion_lock{companion_path, true};
            if (companion_lock.Locked() &&
                RecoverSingleMarkerWithLockHeld(companion_path, recovery_backend, false) ==
                    MarkerRecoveryOutcome::RestoredToSdr) {
                restored_any = true;
            }
        }
        TryRemoveMarkerLockFile(companion_path);
    }
    return restored_any;
}

DisplayHdrMonitor::DisplayHdrMonitor() : DisplayHdrMonitor(false) {}

DisplayHdrMonitor::DisplayHdrMonitor(bool install_process_handlers)
    : install_restore_handlers{install_process_handlers},
      sample_fn{
#ifdef _WIN32
          [](void* w) { return SampleWindowDisplay(w); }
#endif
      },
      hdr_switch{NativeDisplayHdrSwitchBackend()} {
}

DisplayHdrMonitor::DisplayHdrMonitor(DisplayHdrSwitchBackend switch_backend, SampleFn sampler)
    : sample_fn{std::move(sampler)}, hdr_switch{std::move(switch_backend)} {}

DisplayHdrMonitor::~DisplayHdrMonitor() {
    thread.request_stop();
    if (thread.joinable()) {
        thread.join();
    }
    hdr_switch.Release();
#ifdef _WIN32
    DisplayHdrMonitor* expected = this;
    g_crash_restore_monitor.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
#endif
}

bool DisplayHdrMonitor::AcquireAutoHdr(void* target_window, Settings::HdrMode mode,
                                       bool auto_switch,
                                       const std::filesystem::path& marker_path) {
    if (target_window != nullptr) {
        auto_hdr_window.store(target_window, std::memory_order_release);
    }
    const bool was_hdr_switched = hdr_switch.HasSwitchedHdrActive();
    if (!hdr_switch.Acquire(target_window, mode, auto_switch, marker_path)) {
        if (was_hdr_switched && !hdr_switch.HasSwitchedHdrActive() && sample_fn) {
            void* sample_window =
                target_window != nullptr ? target_window : window.load(std::memory_order_acquire);
            if (sample_window == nullptr) {
                sample_window = auto_hdr_window.load(std::memory_order_acquire);
            }
            if (sample_window != nullptr) {
                for (int attempt = 0; attempt < 10; ++attempt) {
                    const auto [info, target] = sample_fn(sample_window);
                    Update(info, target);
                    if (!info || !info->hdr_enabled) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds{50});
                }
            }
        }
        return false;
    }
#ifdef _WIN32
    if (install_restore_handlers) {
        InstallHdrRestoreHandlers(this);
    }
#endif
    if (sample_fn) {
        // Give Windows a short window to finish the SDR->HDR mode transition so the first swapchain
        // sees DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 immediately.
        for (int attempt = 0; attempt < 10; ++attempt) {
            const auto [info, target] = sample_fn(target_window);
            Update(info, target);
            if (info && info->hdr_enabled) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    }
    return true;
}

void DisplayHdrMonitor::ReleaseAutoHdr() {
    const bool was_hdr_switched = hdr_switch.HasSwitchedHdrActive();
    const bool released = hdr_switch.Release();
    if (!released && !(was_hdr_switched && !hdr_switch.HasSwitchedHdrActive())) {
        return;
    }
    if (sample_fn) {
        void* sample_window = window.load(std::memory_order_acquire);
        if (sample_window == nullptr) {
            sample_window = auto_hdr_window.load(std::memory_order_acquire);
        }
        if (sample_window != nullptr) {
            for (int attempt = 0; attempt < 10; ++attempt) {
                const auto [info, target] = sample_fn(sample_window);
                Update(info, target);
                if (!info || !info->hdr_enabled) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            }
        }
    }
}

void DisplayHdrMonitor::ReleaseAutoHdrWithoutSample() {
    hdr_switch.Release();
}

void DisplayHdrMonitor::TryReleaseAutoHdr() noexcept {
    hdr_switch.TryRelease();
}

bool DisplayHdrMonitor::HasPendingAutoHdr() const {
    return hdr_switch.ActiveTarget().has_value();
}

bool DisplayHdrMonitor::RecoverPendingHdrRestore(const std::filesystem::path& marker_path) {
    return WindowsHdrSwitchController::RecoverPendingRestore(marker_path,
                                                             NativeDisplayHdrSwitchBackend());
}

DisplayHdrMonitor& DisplayHdrMonitor::Instance() {
    static DisplayHdrMonitor monitor{true};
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

bool DisplayHdrMonitor::Update(const std::optional<DisplayHdrInfo>& info,
                               const std::optional<DisplayHdrTarget>& target) {
    std::scoped_lock lock{mutex};
    if (info == current && target == current_target) {
        return false;
    }
    current = info;
    current_target = target;
    generation.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

bool DisplayHdrMonitor::UpdateIfUnchanged(u64 expected_generation,
                                          const std::optional<DisplayHdrInfo>& info,
                                          const std::optional<DisplayHdrTarget>& target) {
    std::scoped_lock lock{mutex};
    if (generation.load(std::memory_order_acquire) != expected_generation) {
        return false;
    }
    if (info == current && target == current_target) {
        return false;
    }
    current = info;
    current_target = target;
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
