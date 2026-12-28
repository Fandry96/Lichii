// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/transactional_save_directory.h"
#include "core/file_sys/vfs/vfs_real.h"

namespace FileSys {

namespace FS = Common::FS;

namespace {

std::mutex g_post_commit_mutex;
PostCommitCallback g_post_commit_callback;
std::mutex g_fault_hook_mutex;
SaveJournalFaultHook g_fault_hook;
SaveJournalDirSyncErrorHook g_dir_sync_error_hook;
std::atomic<u64> g_next_commit_owner_id{1};

u64 AllocateCommitOwnerId() {
    return g_next_commit_owner_id.fetch_add(1, std::memory_order_relaxed);
}

bool ShouldInjectFault(SaveJournalFaultPoint point, std::string_view rel_path) {
    SaveJournalFaultHook hook;
    {
        std::scoped_lock lk{g_fault_hook_mutex};
        hook = g_fault_hook;
    }
    return hook && hook(point, rel_path);
}

std::optional<int> GetInjectedDirSyncError(std::string_view dir_path) {
    SaveJournalDirSyncErrorHook hook;
    {
        std::scoped_lock lk{g_fault_hook_mutex};
        hook = g_dir_sync_error_hook;
    }
    return hook ? hook(dir_path) : std::nullopt;
}

bool IsIgnorableDirectorySyncError(int err) {
#ifdef _WIN32
    // FlushFileBuffers (or opening a directory with GENERIC_WRITE) fails with these codes on
    // exFAT, FAT32, SMB/CIFS shares, read-only-attributed folders, virtual drives, and Wine.
    return err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED ||
           err == ERROR_ACCESS_DENIED;
#else
    // Directory fsync fails with these errno codes on Android FUSE/sdcardfs/exFAT, Linux vfat/CIFS,
    // and read-only or virtual mounts that do not implement directory metadata sync.
    return err == EINVAL || err == ENOTSUP || err == EOPNOTSUPP || err == EROFS || err == EBADF;
#endif
}

enum class CommitDecisionStatus {
    Absent,
    Committed,
    Error,
};

std::filesystem::path StripExtendedPathPrefix(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto& wide = path.native();
    const auto is_sep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    const auto is_drive = [](wchar_t c) {
        return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
    };
    if (wide.size() >= 6 && is_sep(wide[0]) && is_sep(wide[1]) && wide[2] == L'?' &&
        is_sep(wide[3])) {
        if (wide.size() >= 8 && (wide[4] == L'U' || wide[4] == L'u') &&
            (wide[5] == L'N' || wide[5] == L'n') && (wide[6] == L'C' || wide[6] == L'c') &&
            is_sep(wide[7])) {
            return std::filesystem::path{LR"(\\)" + wide.substr(8)};
        }
        if (is_drive(wide[4]) && wide[5] == L':') {
            return std::filesystem::path{wide.substr(4)};
        }
    }
#endif
    return path;
}

std::string PathToForwardUTF8(const std::filesystem::path& path) {
    auto out = FS::PathToUTF8String(path);
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

bool SyncFilePath(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto native_path = FS::NativePath(path);
    const HANDLE handle = CreateFileW(
        native_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    const BOOL ok = FlushFileBuffers(handle);
    CloseHandle(handle);
    return ok != FALSE;
#else
    int base_flags = 0;
#ifdef O_CLOEXEC
    base_flags |= O_CLOEXEC;
#endif
    bool opened_rdonly = false;
    int fd = -1;
    do {
        fd = ::open(path.c_str(), O_RDWR | base_flags);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0 && (errno == EACCES || errno == EPERM || errno == EROFS || errno == ETXTBSY)) {
        do {
            fd = ::open(path.c_str(), O_RDONLY | base_flags);
        } while (fd < 0 && errno == EINTR);
        opened_rdonly = fd >= 0;
    }
    if (fd < 0) {
        return false;
    }
    bool ok = true;
    while (::fsync(fd) != 0) {
        const int err = errno;
        if (err == EINTR) {
            continue;
        }
        // Strict POSIX mounts can reject fsync on an O_RDONLY fallback descriptor with
        // EBADF/EINVAL, and FUSE/virtual mounts without fsync return EINVAL/ENOTSUP/EOPNOTSUPP.
        if ((opened_rdonly && (err == EBADF || err == EROFS)) || err == EINVAL ||
            err == ENOTSUP || err == EOPNOTSUPP) {
            ok = true;
        } else {
            ok = false;
        }
        break;
    }
    ::close(fd);
    return ok;
#endif
}

bool SyncDirectoryPath(const std::filesystem::path& dir) {
    const auto logical_dir = StripExtendedPathPrefix(dir);
    const auto dir_utf8 = PathToForwardUTF8(logical_dir);
    if (ShouldInjectFault(SaveJournalFaultPoint::SyncDirectory, dir_utf8)) {
        return false;
    }
    if (const auto injected_err = GetInjectedDirSyncError(dir_utf8); injected_err.has_value()) {
        return IsIgnorableDirectorySyncError(*injected_err);
    }
#ifdef _WIN32
    const auto native_dir = FS::NativePath(logical_dir);
    const HANDLE handle = CreateFileW(
        native_dir.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return IsIgnorableDirectorySyncError(static_cast<int>(GetLastError()));
    }
    if (FlushFileBuffers(handle) != FALSE) {
        CloseHandle(handle);
        return true;
    }
    const DWORD flush_err = GetLastError();
    CloseHandle(handle);
    return IsIgnorableDirectorySyncError(static_cast<int>(flush_err));
#else
    int flags = O_RDONLY;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
    int fd = -1;
    do {
        fd = ::open(dir.c_str(), flags);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        const int open_err = errno;
        return open_err == EINVAL || open_err == ENOTSUP || open_err == EOPNOTSUPP;
    }
    bool ok = true;
    while (::fsync(fd) != 0) {
        const int err = errno;
        if (err == EINTR) {
            continue;
        }
        if (!IsIgnorableDirectorySyncError(err)) {
            ok = false;
        }
        break;
    }
    ::close(fd);
    return ok;
#endif
}

bool SyncDirectorySet(const std::set<std::filesystem::path>& dirs) {
    for (const auto& dir : dirs) {
        if (!dir.empty() && !SyncDirectoryPath(dir)) {
            return false;
        }
    }
    return true;
}

bool ReadJsonU64(const nlohmann::json& obj, const char* key, u64& out) {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number_unsigned() || it->is_boolean()) {
        return false;
    }
    out = it->get<u64>();
    return true;
}

bool TryExtractStringArray(const nlohmann::json& obj, std::string_view key,
                           std::vector<std::string>& out) {
    out.clear();
    const std::string key_str{key};
    const auto it = obj.find(key_str);
    if (it == obj.end()) {
        return true;
    }
    if (!it->is_array()) {
        return false;
    }
    out.reserve(it->size());
    for (const auto& item : *it) {
        if (!item.is_string()) {
            out.clear();
            return false;
        }
        out.push_back(item.get<std::string>());
    }
    return true;
}

CommitDecisionStatus InspectMultiCommitDecision(const std::filesystem::path& decision_path,
                                                u64 tx_id,
                                                std::vector<std::string>& out_markers) {
    out_markers.clear();
    if (decision_path.empty()) {
        return CommitDecisionStatus::Absent;
    }
    if (tx_id == 0) {
        return CommitDecisionStatus::Error;
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(FS::NativePath(decision_path), ec);
    if (ec) {
        return CommitDecisionStatus::Error;
    }
    if (!exists) {
        return CommitDecisionStatus::Absent;
    }
    std::string raw;
    {
        FS::IOFile file{decision_path, FS::FileAccessMode::Read};
        const u64 file_size = file.IsOpen() ? file.GetSize() : 0;
        if (!file.IsOpen() || file_size == 0) {
            return CommitDecisionStatus::Error;
        }
        raw.resize(file_size);
        if (file.ReadSpan(std::span<char>{raw}) != raw.size()) {
            return CommitDecisionStatus::Error;
        }
    }
    const auto j = nlohmann::json::parse(raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return CommitDecisionStatus::Error;
    }
    const auto committed_it = j.find("committed");
    if (committed_it == j.end() || !committed_it->is_boolean()) {
        return CommitDecisionStatus::Error;
    }
    u64 file_tx_id = 0;
    if (!ReadJsonU64(j, "tx_id", file_tx_id) || file_tx_id != tx_id) {
        return CommitDecisionStatus::Error;
    }
    if (!TryExtractStringArray(j, "markers", out_markers)) {
        return CommitDecisionStatus::Error;
    }
    return committed_it->get<bool>() ? CommitDecisionStatus::Committed
                                     : CommitDecisionStatus::Absent;
}

void CleanupDecisionFileIfAllRecovered(const std::filesystem::path& decision_path,
                                       const std::vector<std::string>& markers) {
    if (decision_path.empty()) {
        return;
    }
    std::error_code ec;
    std::set<std::filesystem::path> marker_dirs_to_sync;
    for (const auto& marker_utf8 : markers) {
        const auto marker_path = std::filesystem::path{FS::ToU8String(marker_utf8)};
        if (std::filesystem::exists(FS::NativePath(marker_path), ec) || ec) {
            return;
        }
        const auto marker_dir = marker_path.parent_path();
        if (!marker_dir.empty()) {
            const bool marker_dir_exists =
                std::filesystem::exists(FS::NativePath(marker_dir), ec);
            if (ec) {
                return;
            }
            if (marker_dir_exists) {
                marker_dirs_to_sync.insert(marker_dir);
            } else if (const auto parent = marker_dir.parent_path(); !parent.empty()) {
                const bool parent_exists = std::filesystem::exists(FS::NativePath(parent), ec);
                if (ec) {
                    return;
                }
                if (parent_exists) {
                    marker_dirs_to_sync.insert(parent);
                }
            }
        }
    }
    if (!SyncDirectorySet(marker_dirs_to_sync)) {
        return;
    }
    std::filesystem::remove(FS::NativePath(decision_path), ec);
}

PostCommitCallback GetSavePostCommitCallback() {
    std::scoped_lock lk{g_post_commit_mutex};
    return g_post_commit_callback;
}

void InvokePostCommitCallback(const std::filesystem::path& committed_dir,
                              const SaveTransactionMeta& meta) {
    auto cb = GetSavePostCommitCallback();
    if (!cb) {
        return;
    }
    try {
        cb(committed_dir, meta);
    } catch (const std::exception& e) {
        LOG_ERROR(Service_FS, "Save post-commit callback failed: {}", e.what());
    } catch (...) {
        LOG_ERROR(Service_FS, "Save post-commit callback failed with unknown exception");
    }
}

std::filesystem::path NormalizeLiveDirPath(const std::filesystem::path& path) {
    std::error_code ec;
    const auto logical = StripExtendedPathPrefix(path);
    auto normalized = std::filesystem::weakly_canonical(FS::NativePath(logical), ec);
    if (ec || normalized.empty()) {
        normalized = logical.lexically_normal();
    } else {
        normalized = StripExtendedPathPrefix(normalized);
    }
    return FS::RemoveTrailingSeparators(normalized);
}

bool IsSingleEntryName(std::string_view name) {
    return !name.empty() && name != "." && name != ".." &&
           name.find('/') == std::string_view::npos &&
           name.find('\\') == std::string_view::npos;
}

bool IsPathUnderOrEqual(std::string_view path, std::string_view prefix) {
    if (prefix.empty()) {
        return true;
    }
    if (path == prefix) {
        return true;
    }
    return path.size() > prefix.size() && path.starts_with(prefix) &&
           path[prefix.size()] == '/';
}

std::optional<std::string> ResolveRelativePath(std::string_view base_rel, std::string_view input) {
    std::vector<std::string_view> components;
    for (const auto part : FS::SplitPathComponents(base_rel)) {
        if (!part.empty() && part != ".") {
            components.push_back(part);
        }
    }
    for (const auto part : FS::SplitPathComponents(input)) {
        if (part.empty() || part == ".") {
            continue;
        }
        if (part == "..") {
            if (components.empty()) {
                return std::nullopt;
            }
            components.pop_back();
        } else {
            components.push_back(part);
        }
    }
    std::string out;
    for (std::size_t i = 0; i < components.size(); ++i) {
        if (i != 0) {
            out.push_back('/');
        }
        out.append(components[i]);
    }
    return out;
}

std::string JoinRelPath(std::string_view base_rel, std::string_view name) {
    if (base_rel.empty()) {
        return std::string{name};
    }
    if (name.empty()) {
        return std::string{base_rel};
    }
    std::string out;
    out.reserve(base_rel.size() + 1 + name.size());
    out.append(base_rel);
    out.push_back('/');
    out.append(name);
    return out;
}

std::string_view ExtractLeafName(std::string_view rel) {
    const auto sep = rel.find_last_of('/');
    return sep == std::string_view::npos ? rel : rel.substr(sep + 1);
}

std::string ExtractParentRel(std::string_view rel) {
    const auto sep = rel.find_last_of('/');
    return sep == std::string_view::npos ? std::string{} : std::string{rel.substr(0, sep)};
}

std::vector<std::string> CollectAncestors(std::string_view rel) {
    std::vector<std::string> out;
    std::string current;
    for (const auto part : FS::SplitPathComponents(rel)) {
        if (part.empty() || part == ".") {
            continue;
        }
        current = JoinRelPath(current, part);
        out.push_back(current);
    }
    return out;
}

std::vector<std::string> SortPathsDeepestFirst(std::vector<std::string> paths) {
    std::sort(paths.begin(), paths.end(), [](const std::string& a, const std::string& b) {
        const auto depth_a = std::count(a.begin(), a.end(), '/');
        const auto depth_b = std::count(b.begin(), b.end(), '/');
        if (depth_a != depth_b) {
            return depth_a > depth_b;
        }
        return a > b;
    });
    return paths;
}

void CleanupEmptyJournalDir(const std::filesystem::path& journal_dir) {
    std::error_code ec;
    const auto native_dir = FS::NativePath(journal_dir);
    if (std::filesystem::exists(native_dir, ec) && !ec &&
        std::filesystem::is_empty(native_dir, ec) && !ec) {
        std::filesystem::remove(native_dir, ec);
    }
}

} // Anonymous namespace

void SetSavePostCommitCallback(PostCommitCallback cb) {
    std::scoped_lock lk{g_post_commit_mutex};
    g_post_commit_callback = std::move(cb);
}

void SetSaveJournalFaultHookForTest(SaveJournalFaultHook hook) {
    std::scoped_lock lk{g_fault_hook_mutex};
    g_fault_hook = std::move(hook);
}

void SetSaveJournalDirSyncErrorHookForTest(SaveJournalDirSyncErrorHook hook) {
    std::scoped_lock lk{g_fault_hook_mutex};
    g_dir_sync_error_hook = std::move(hook);
}

struct TransactionalSaveDirectory::TransactionState {
    std::mutex mutex;
    std::filesystem::path live_dir;
    std::filesystem::path journal_dir;
    std::filesystem::path work_dir;
    std::filesystem::path prev_dir;
    std::filesystem::path committing_marker;
    std::filesystem::path stage_tmp_file;
    std::filesystem::path prev_sync_pending_marker;
    std::string live_dir_utf8;
    std::string work_dir_utf8;
    RealVfsFilesystem* backing_vfs{};
    mutable RealVfsFilesystem live_vfs;
    RealVfsFilesystem work_vfs;
    SaveTransactionMeta meta{};
    std::shared_ptr<std::atomic_bool> writeback_failed{std::make_shared<std::atomic_bool>(false)};

    // Per-file COW overlay state
    std::set<std::string> staged_files;
    std::set<std::string> tombstones;
    std::set<std::string> created_dirs;

    // Two-phase commit rollback tracking
    std::vector<std::string> prepared_prev_files;
    std::vector<std::string> prepared_created_files;
    std::vector<std::string> prepared_created_dirs;
    std::vector<std::string> prepared_removed_dirs;

    bool dirty{};
    bool prepared{};
    bool finalize_cleanup_pending{};
    bool revert_pending{};
    bool revert_cleanup_pending{};
    bool recovery_failed{};
    bool marker_sync_pending{};
    bool prepared_by_multi_commit{};
    u64 prepared_owner_id{};
    u64 pending_direct_commit_owner{};
    std::filesystem::path prepared_decision_file;
    u64 generation{};

    bool IsCommitLocked() const {
        return prepared || finalize_cleanup_pending || recovery_failed;
    }

    TransactionState(std::filesystem::path canonical_live_dir, RealVfsFilesystem* backing_vfs_,
                     SaveTransactionMeta meta_)
        : live_dir(std::move(canonical_live_dir)), backing_vfs(backing_vfs_),
          meta(std::move(meta_)) {
        const auto parent = live_dir.parent_path();
        const auto leaf = FS::PathToUTF8String(live_dir.filename());
        journal_dir = parent / ".lichii_save_journal";
        work_dir = journal_dir / FS::ToU8String(leaf + ".work");
        prev_dir = journal_dir / FS::ToU8String(leaf + ".prev");
        committing_marker = journal_dir / FS::ToU8String(leaf + ".committing");
        stage_tmp_file = journal_dir / FS::ToU8String(leaf + ".stage_tmp");
        prev_sync_pending_marker = journal_dir / FS::ToU8String(leaf + ".prev_sync_pending");
        live_dir_utf8 = PathToForwardUTF8(live_dir);
        work_dir_utf8 = PathToForwardUTF8(work_dir);

        work_vfs.RegisterWritebackObserver(work_dir_utf8, writeback_failed);
        RecoverOnOpenLocked(true);
    }

    bool RestoreLiveFromBackupLocked(const std::vector<std::string>& created_files,
                                     const std::vector<std::string>& created_dirs_list,
                                     const std::vector<std::string>& removed_dirs,
                                     const std::vector<std::string>& prev_files,
                                     bool remove_marker_and_prev) {
        std::error_code ec;
        std::filesystem::remove(FS::NativePath(stage_tmp_file), ec);
        if (ec) {
            return false;
        }

        std::set<std::filesystem::path> live_dirs_to_sync;
        if (std::filesystem::is_directory(FS::NativePath(live_dir), ec) && !ec) {
            live_dirs_to_sync.insert(live_dir);
        } else if (ec) {
            return false;
        }
        const auto add_existing_dir_to_sync = [&](const std::filesystem::path& dir) -> bool {
            if (dir.empty()) {
                return true;
            }
            std::error_code dir_ec;
            const auto dir_st = std::filesystem::symlink_status(FS::NativePath(dir), dir_ec);
            if (dir_ec) {
                if (dir_ec == std::errc::no_such_file_or_directory ||
                    dir_ec == std::errc::not_a_directory) {
                    return true;
                }
                return false;
            }
            if (dir_st.type() == std::filesystem::file_type::directory) {
                live_dirs_to_sync.insert(dir);
            }
            return true;
        };

        // 1. Remove newly created files only when a non-directory file was actually published.
        for (const auto& rel : created_files) {
            const auto target = LiveTargetPath(rel);
            const auto native_target = FS::NativePath(target);
            const auto st = std::filesystem::symlink_status(native_target, ec);
            if (ec) {
                if (ec == std::errc::no_such_file_or_directory ||
                    ec == std::errc::not_a_directory) {
                    ec.clear();
                    if (!add_existing_dir_to_sync(target.parent_path())) {
                        return false;
                    }
                    continue;
                }
                return false;
            }
            if (st.type() == std::filesystem::file_type::not_found) {
                if (!add_existing_dir_to_sync(target.parent_path())) {
                    return false;
                }
                continue;
            }
            if (st.type() == std::filesystem::file_type::directory) {
                continue;
            }
            if (!std::filesystem::remove(native_target, ec) || ec) {
                return false;
            }
            live_dirs_to_sync.insert(target.parent_path());
        }

        // 2. Remove replacement created directories deepest-first BEFORE restoring backed-up files.
        for (const auto& rel : SortPathsDeepestFirst(created_dirs_list)) {
            const auto dir_path = LiveTargetPath(rel);
            const auto native_dir_path = FS::NativePath(dir_path);
            const auto st = std::filesystem::symlink_status(native_dir_path, ec);
            if (ec) {
                if (ec == std::errc::no_such_file_or_directory ||
                    ec == std::errc::not_a_directory) {
                    ec.clear();
                    if (!add_existing_dir_to_sync(dir_path.parent_path())) {
                        return false;
                    }
                    continue;
                }
                return false;
            }
            if (st.type() == std::filesystem::file_type::not_found) {
                if (!add_existing_dir_to_sync(dir_path.parent_path())) {
                    return false;
                }
                continue;
            }
            if (st.type() == std::filesystem::file_type::directory) {
                if (!std::filesystem::remove(native_dir_path, ec) || ec) {
                    return false;
                }
                live_dirs_to_sync.erase(dir_path);
                live_dirs_to_sync.insert(dir_path.parent_path());
            }
        }

        // 3. Recreate directories removed during prepare.
        for (const auto& rel : removed_dirs) {
            const auto dir_path = LiveTargetPath(rel);
            if (!FS::CreateDirs(dir_path)) {
                return false;
            }
            live_dirs_to_sync.insert(dir_path);
            live_dirs_to_sync.insert(dir_path.parent_path());
        }

        // 4. Restore backed-up files atomically from prev_dir without consuming prev_dir until done.
        const auto native_stage_tmp = FS::NativePath(stage_tmp_file);
        for (const auto& rel : prev_files) {
            const auto backup = prev_dir / FS::ToU8String(rel);
            const auto native_backup = FS::NativePath(backup);
            const auto target = LiveTargetPath(rel);
            const bool backup_exists = std::filesystem::exists(native_backup, ec);
            if (ec || !backup_exists || !FS::CreateParentDirs(target)) {
                return false;
            }
            std::filesystem::copy_file(native_backup, native_stage_tmp,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                std::filesystem::remove(native_stage_tmp, ec);
                return false;
            }
            if (!SyncFilePath(stage_tmp_file)) {
                std::filesystem::remove(native_stage_tmp, ec);
                return false;
            }
            if (ShouldInjectFault(SaveJournalFaultPoint::RestoreReplace, rel)) {
                std::filesystem::remove(native_stage_tmp, ec);
                return false;
            }
            ec = live_vfs.ReplaceFileContents(stage_tmp_file, target);
            if (ec) {
                std::filesystem::remove(native_stage_tmp, ec);
                return false;
            }
            if (!SyncFilePath(target)) {
                return false;
            }
            live_dirs_to_sync.insert(target.parent_path());
        }

        if (!SyncDirectorySet(live_dirs_to_sync)) {
            return false;
        }

        // 5. Remove journal marker and backup only after all restorations are durable.
        if (remove_marker_and_prev) {
            return CleanupCommitMarkerAndBackupLocked();
        }
        return true;
    }

    bool CleanupCommitMarkerAndBackupLocked() {
        std::error_code ec;
        if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
            return false;
        }
        const auto native_marker = FS::NativePath(committing_marker);
        const bool marker_exists = std::filesystem::exists(native_marker, ec);
        if (ec) {
            return false;
        }
        bool need_journal_sync = marker_sync_pending;
        if (marker_exists) {
            if (!std::filesystem::remove(native_marker, ec) || ec) {
                return false;
            }
            marker_sync_pending = true;
            need_journal_sync = true;
        }
        const bool prev_exists = std::filesystem::exists(FS::NativePath(prev_dir), ec);
        if (ec) {
            return false;
        }
        if (need_journal_sync || prev_exists) {
            if (!SyncDirectoryPath(journal_dir)) {
                return false;
            }
            marker_sync_pending = false;
        }
        if (prev_exists && (ShouldInjectFault(SaveJournalFaultPoint::RemoveBackupDir, {}) ||
                            !FS::RemoveDirRecursively(prev_dir))) {
            return false;
        }
        return true;
    }

    bool RecoverOnOpenLocked(bool discard_work) {
        std::error_code ec;
        std::filesystem::remove(FS::NativePath(stage_tmp_file), ec);
        std::filesystem::remove(
            FS::NativePath(journal_dir / FS::ToU8String(
                                             FS::PathToUTF8String(committing_marker.filename()) +
                                             ".tmp")),
            ec);

        const auto native_committing = FS::NativePath(committing_marker);
        const auto native_live = FS::NativePath(live_dir);
        const auto native_prev = FS::NativePath(prev_dir);
        const auto native_work = FS::NativePath(work_dir);
        const auto native_prev_sync_pending = FS::NativePath(prev_sync_pending_marker);
        const auto native_journal = FS::NativePath(journal_dir);

        const bool has_committing = std::filesystem::exists(native_committing, ec);
        if (ec) {
            recovery_failed = true;
            return false;
        }
        const bool has_live = std::filesystem::exists(native_live, ec);
        if (ec) {
            recovery_failed = true;
            return false;
        }
        const bool has_prev = std::filesystem::exists(native_prev, ec);
        if (ec) {
            recovery_failed = true;
            return false;
        }
        const bool has_work = std::filesystem::exists(native_work, ec);
        if (ec) {
            recovery_failed = true;
            return false;
        }
        const bool has_prev_sync_pending = std::filesystem::exists(native_prev_sync_pending, ec);
        if (ec) {
            recovery_failed = true;
            return false;
        }

        if (has_committing) {
            std::string raw_manifest;
            bool read_error = false;
            {
                FS::IOFile marker{committing_marker, FS::FileAccessMode::Read};
                if (!marker.IsOpen()) {
                    read_error = true;
                } else if (marker.GetSize() > 0) {
                    raw_manifest.resize(marker.GetSize());
                    if (marker.ReadSpan(std::span<char>{raw_manifest}) != raw_manifest.size()) {
                        raw_manifest.clear();
                        read_error = true;
                    }
                }
            }
            if (read_error) {
                recovery_failed = true;
                return false;
            }

            if (!raw_manifest.empty()) {
                const auto j = nlohmann::json::parse(raw_manifest, nullptr, false);
                if (j.is_discarded() || !j.is_object()) {
                    LOG_ERROR(Service_FS, "Invalid save journal manifest {}",
                              PathToForwardUTF8(committing_marker));
                    recovery_failed = true;
                    return false;
                }
                const auto version_it = j.find("version");
                if (version_it == j.end() || !version_it->is_number_integer() ||
                    version_it->is_boolean() || version_it->get<s64>() != 2) {
                    LOG_ERROR(Service_FS, "Invalid save journal manifest version in {}",
                              PathToForwardUTF8(committing_marker));
                    recovery_failed = true;
                    return false;
                }

                u64 tx_id = 0;
                if (j.contains("tx_id") && !ReadJsonU64(j, "tx_id", tx_id)) {
                    LOG_ERROR(Service_FS, "Invalid save journal manifest tx_id in {}",
                              PathToForwardUTF8(committing_marker));
                    recovery_failed = true;
                    return false;
                }

                std::string decision_utf8;
                if (const auto dec_it = j.find("decision_file"); dec_it != j.end()) {
                    if (!dec_it->is_string()) {
                        LOG_ERROR(Service_FS, "Invalid save journal manifest decision_file in {}",
                                  PathToForwardUTF8(committing_marker));
                        recovery_failed = true;
                        return false;
                    }
                    decision_utf8 = dec_it->get<std::string>();
                }
                if (!decision_utf8.empty() && tx_id == 0) {
                    LOG_ERROR(Service_FS, "Missing save journal manifest tx_id for decision {}",
                              decision_utf8);
                    recovery_failed = true;
                    return false;
                }

                std::vector<std::string> decision_markers;
                const std::filesystem::path decision_path =
                    decision_utf8.empty() ? std::filesystem::path{}
                                          : std::filesystem::path{FS::ToU8String(decision_utf8)};

                switch (InspectMultiCommitDecision(decision_path, tx_id, decision_markers)) {
                case CommitDecisionStatus::Committed: {
                    // Shared multi-commit decision was recorded as committed: finalize forward.
                    if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
                        recovery_failed = true;
                        return false;
                    }
                    if (!std::filesystem::remove(native_committing, ec) || ec) {
                        recovery_failed = true;
                        return false;
                    }
                    marker_sync_pending = true;
                    if (!SyncDirectoryPath(journal_dir)) {
                        recovery_failed = true;
                        return false;
                    }
                    marker_sync_pending = false;
                    const bool finalized_prepared = prepared || finalize_cleanup_pending;
                    if (prepared) {
                        prepared = false;
                        revert_pending = false;
                        revert_cleanup_pending = false;
                        finalize_cleanup_pending = true;
                        prepared_prev_files.clear();
                        prepared_created_files.clear();
                        prepared_created_dirs.clear();
                        prepared_removed_dirs.clear();
                    }
                    const bool prev_exists = std::filesystem::exists(native_prev, ec);
                    if (ec || (prev_exists && !FS::RemoveDirRecursively(prev_dir))) {
                        recovery_failed = true;
                        return false;
                    }
                    if (discard_work || finalized_prepared) {
                        work_vfs.CloseFilesUnderPath(work_dir_utf8);
                        FS::RemoveDirRecursively(work_dir);
                    }
                    if (finalized_prepared) {
                        staged_files.clear();
                        tombstones.clear();
                        created_dirs.clear();
                        prepared_prev_files.clear();
                        prepared_created_files.clear();
                        prepared_created_dirs.clear();
                        prepared_removed_dirs.clear();
                        prepared = false;
                        finalize_cleanup_pending = false;
                        revert_pending = false;
                        revert_cleanup_pending = false;
                        prepared_by_multi_commit = false;
                        prepared_owner_id = 0;
                        pending_direct_commit_owner = 0;
                        prepared_decision_file.clear();
                        dirty = false;
                        ++generation;
                    }
                    CleanupDecisionFileIfAllRecovered(decision_path, decision_markers);
                    recovery_failed = false;
                    CleanupEmptyJournalDir(journal_dir);
                    return finalized_prepared;
                }
                case CommitDecisionStatus::Error:
                    LOG_ERROR(Service_FS,
                              "Failed to inspect multi-commit decision {} for {}; retaining journal",
                              decision_utf8, live_dir_utf8);
                    recovery_failed = true;
                    return false;
                case CommitDecisionStatus::Absent:
                    break;
                }

                std::vector<std::string> created_files;
                std::vector<std::string> created_dirs_list;
                std::vector<std::string> removed_dirs;
                std::vector<std::string> prev_files;
                if (!TryExtractStringArray(j, "created_files", created_files) ||
                    !TryExtractStringArray(j, "created_dirs", created_dirs_list) ||
                    !TryExtractStringArray(j, "removed_dirs", removed_dirs) ||
                    !TryExtractStringArray(j, "prev_files", prev_files)) {
                    LOG_ERROR(Service_FS, "Invalid save journal manifest arrays in {}",
                              PathToForwardUTF8(committing_marker));
                    recovery_failed = true;
                    return false;
                }

                if (!RestoreLiveFromBackupLocked(created_files, created_dirs_list, removed_dirs,
                                                 prev_files, true)) {
                    LOG_ERROR(Service_FS,
                              "Save journal recovery failed for {}; retaining journal",
                              live_dir_utf8);
                    recovery_failed = true;
                    return false;
                }

                if (discard_work) {
                    work_vfs.CloseFilesUnderPath(work_dir_utf8);
                    FS::RemoveDirRecursively(work_dir);
                }
                recovery_failed = false;
            } else {
                // Legacy v1 mid-swap marker (empty committing_marker).
                if (!has_live) {
                    if (has_prev) {
                        std::filesystem::rename(native_prev, native_live, ec);
                        if (ec) {
                            recovery_failed = true;
                            return false;
                        }
                    } else if (has_work) {
                        std::filesystem::rename(native_work, native_live, ec);
                        if (ec) {
                            recovery_failed = true;
                            return false;
                        }
                    }
                }
                if (!std::filesystem::exists(native_live, ec) || ec) {
                    recovery_failed = true;
                    return false;
                }
                if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
                    recovery_failed = true;
                    return false;
                }
                if (!std::filesystem::remove(native_committing, ec) || ec) {
                    recovery_failed = true;
                    return false;
                }
                marker_sync_pending = true;
                if (!SyncDirectoryPath(journal_dir)) {
                    recovery_failed = true;
                    return false;
                }
                marker_sync_pending = false;
                const bool prev_exists = std::filesystem::exists(native_prev, ec);
                if (ec || (prev_exists && !FS::RemoveDirRecursively(prev_dir))) {
                    recovery_failed = true;
                    return false;
                }
                if (discard_work) {
                    work_vfs.CloseFilesUnderPath(work_dir_utf8);
                    FS::RemoveDirRecursively(work_dir);
                }
                recovery_failed = false;
            }
        } else {
            if (marker_sync_pending) {
                const bool journal_exists = std::filesystem::exists(native_journal, ec);
                if (ec || (journal_exists && !SyncDirectoryPath(journal_dir))) {
                    recovery_failed = true;
                    return false;
                }
                marker_sync_pending = false;
            }
            if (has_work && discard_work) {
                work_vfs.CloseFilesUnderPath(work_dir_utf8);
                FS::RemoveDirRecursively(work_dir);
            }
            bool need_restored_live_barriers = has_prev_sync_pending;
            if (has_prev) {
                if (!has_live) {
                    {
                        FS::IOFile pending_marker{prev_sync_pending_marker,
                                                  FS::FileAccessMode::Write};
                        if (!pending_marker.IsOpen() || !pending_marker.Commit() ||
                            !pending_marker.Close()) {
                            recovery_failed = true;
                            return false;
                        }
                    }
                    if (!SyncDirectoryPath(journal_dir)) {
                        recovery_failed = true;
                        return false;
                    }
                    std::filesystem::rename(native_prev, native_live, ec);
                    if (ec) {
                        recovery_failed = true;
                        return false;
                    }
                    need_restored_live_barriers = true;
                } else {
                    if (!SyncDirectoryPath(journal_dir) || !FS::RemoveDirRecursively(prev_dir)) {
                        recovery_failed = true;
                        return false;
                    }
                }
            }
            if (need_restored_live_barriers) {
                const bool journal_exists = std::filesystem::exists(native_journal, ec);
                if (ec) {
                    recovery_failed = true;
                    return false;
                }
                if ((journal_exists && !SyncDirectoryPath(journal_dir)) ||
                    (!live_dir.parent_path().empty() &&
                     !SyncDirectoryPath(live_dir.parent_path()))) {
                    recovery_failed = true;
                    return false;
                }
                std::filesystem::remove(native_prev_sync_pending, ec);
                if (ec) {
                    recovery_failed = true;
                    return false;
                }
            }
            recovery_failed = false;
        }

        CleanupEmptyJournalDir(journal_dir);
        return false;
    }

    std::filesystem::path WorkTargetPath(std::string_view entry_rel_path) const {
        if (entry_rel_path.empty()) {
            return work_dir;
        }
        return work_dir / FS::ToU8String(entry_rel_path);
    }

    std::filesystem::path LiveTargetPath(std::string_view entry_rel_path) const {
        if (entry_rel_path.empty()) {
            return live_dir;
        }
        return live_dir / FS::ToU8String(entry_rel_path);
    }

    bool IsAncestorTombstonedLocked(std::string_view entry_rel_path) const {
        if (entry_rel_path.empty()) {
            return false;
        }
        for (const auto& anc : CollectAncestors(entry_rel_path)) {
            if (tombstones.contains(anc)) {
                return true;
            }
        }
        return false;
    }

    VfsEntryType ResolveEntryTypeLocked(std::string_view entry_rel_path) const {
        if (entry_rel_path.empty()) {
            return VfsEntryType::Directory;
        }
        const std::string key{entry_rel_path};
        if (staged_files.contains(key)) {
            return VfsEntryType::File;
        }
        if (created_dirs.contains(key)) {
            return VfsEntryType::Directory;
        }
        if (IsAncestorTombstonedLocked(key)) {
            return VfsEntryType::None;
        }
        // If an ancestor was replaced by a staged file, nothing below it exists.
        std::string prefix;
        for (const auto part : FS::SplitPathComponents(entry_rel_path)) {
            if (part.empty() || part == ".") {
                continue;
            }
            if (!prefix.empty() && staged_files.contains(prefix)) {
                return VfsEntryType::None;
            }
            prefix = JoinRelPath(prefix, part);
        }
        return live_vfs.GetEntryType(JoinRelPath(live_dir_utf8, entry_rel_path));
    }

    bool EnsureWorkDirAndParentsLocked(std::string_view rel_dir) {
        if (!FS::CreateDirs(journal_dir) || !FS::CreateDirs(work_dir)) {
            return false;
        }
        if (rel_dir.empty()) {
            return true;
        }
        for (const auto& anc : CollectAncestors(rel_dir)) {
            if (staged_files.contains(anc)) {
                return false;
            }
            if (!FS::CreateDirs(WorkTargetPath(anc))) {
                return false;
            }
            created_dirs.insert(anc);
        }
        return true;
    }

    bool CloseLiveHandlesForPathsLocked(const std::vector<std::string>& rel_paths) {
        if (rel_paths.empty()) {
            return true;
        }
        std::vector<std::string> targets;
        targets.reserve(rel_paths.size());
        for (const auto& rel : rel_paths) {
            targets.push_back(JoinRelPath(live_dir_utf8, rel));
        }
        bool ok = live_vfs.CloseFilesUnderPaths(targets);
        if (backing_vfs != nullptr) {
            ok = backing_vfs->CloseFilesUnderPaths(targets) && ok;
        }
        return ok;
    }

    bool MaterializeFileForWriteLocked(const std::string& target_rel_path, bool copy_existing) {
        if (IsCommitLocked()) {
            return false;
        }
        if (staged_files.contains(target_rel_path)) {
            dirty = true;
            return true;
        }
        if (ResolveEntryTypeLocked(target_rel_path) != VfsEntryType::File) {
            return false;
        }
        if (!EnsureWorkDirAndParentsLocked(ExtractParentRel(target_rel_path))) {
            return false;
        }
        if (copy_existing) {
            const auto src = LiveTargetPath(target_rel_path);
            const auto dst = WorkTargetPath(target_rel_path);
            std::error_code ec;
            std::filesystem::copy_file(FS::NativePath(src), FS::NativePath(dst),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                LOG_ERROR(Service_FS, "Failed to materialize save file {} to {}: {}",
                          PathToForwardUTF8(src), PathToForwardUTF8(dst), ec.message());
                return false;
            }
        }
        staged_files.insert(target_rel_path);
        dirty = true;
        ++generation;
        return true;
    }

    bool DeleteDirRecursiveLocked(const std::string& rel_dir) {
        if (IsCommitLocked()) {
            return false;
        }
        const auto type = ResolveEntryTypeLocked(rel_dir);
        if (type == VfsEntryType::File) {
            return false;
        }
        if (type == VfsEntryType::None) {
            return true;
        }

        std::erase_if(staged_files,
                      [&](const std::string& p) { return IsPathUnderOrEqual(p, rel_dir); });
        std::erase_if(created_dirs,
                      [&](const std::string& p) { return IsPathUnderOrEqual(p, rel_dir); });

        work_vfs.CloseFilesUnderPath(JoinRelPath(work_dir_utf8, rel_dir));
        FS::RemoveDirRecursively(WorkTargetPath(rel_dir));

        const auto live_target = LiveTargetPath(rel_dir);
        const auto native_live_target = FS::NativePath(live_target, FS::PathUsage::Tree);
        std::error_code status_ec;
        if (std::filesystem::exists(native_live_target, status_ec) && !status_ec &&
            std::filesystem::is_directory(native_live_target, status_ec) && !status_ec) {
            tombstones.insert(rel_dir);
            std::error_code iter_ec;
            for (std::filesystem::recursive_directory_iterator
                     it(native_live_target,
                        std::filesystem::directory_options::skip_permission_denied, iter_ec),
                 end;
                 !iter_ec && it != end; it.increment(iter_ec)) {
                const auto sub_rel =
                    PathToForwardUTF8(it->path().lexically_relative(native_live_target));
                if (!sub_rel.empty() && sub_rel != ".") {
                    tombstones.insert(JoinRelPath(rel_dir, sub_rel));
                }
            }
        }

        dirty = true;
        ++generation;
        return true;
    }

    std::map<std::string, VfsEntryType, std::less<>> GetEntriesForDirLocked(
        std::string_view dir_rel) const {
        if (ResolveEntryTypeLocked(dir_rel) != VfsEntryType::Directory) {
            return {};
        }

        std::map<std::string, VfsEntryType, std::less<>> out;

        const std::string dir_key{dir_rel};
        if (!staged_files.contains(dir_key) && !IsAncestorTombstonedLocked(dir_rel) &&
            live_vfs.GetEntryType(JoinRelPath(live_dir_utf8, dir_rel)) == VfsEntryType::Directory) {
            const auto live_sub =
                live_vfs.OpenDirectory(JoinRelPath(live_dir_utf8, dir_rel), OpenMode::Read);
            if (live_sub) {
                for (const auto& [name, type] : live_sub->GetEntries()) {
                    const auto child_rel = JoinRelPath(dir_rel, name);
                    if (!tombstones.contains(child_rel)) {
                        out.insert_or_assign(name, type);
                    }
                }
            }
        }

        for (const auto& d : created_dirs) {
            if (ExtractParentRel(d) == dir_rel) {
                out.insert_or_assign(std::string{ExtractLeafName(d)}, VfsEntryType::Directory);
            }
        }
        for (const auto& f : staged_files) {
            if (ExtractParentRel(f) == dir_rel) {
                out.insert_or_assign(std::string{ExtractLeafName(f)}, VfsEntryType::File);
            }
        }

        return out;
    }

    bool RenameFileLocked(const std::string& old_rel, const std::string& new_rel) {
        if (IsCommitLocked()) {
            return false;
        }
        if (old_rel == new_rel || ResolveEntryTypeLocked(old_rel) != VfsEntryType::File ||
            ResolveEntryTypeLocked(new_rel) != VfsEntryType::None) {
            return false;
        }
        if (staged_files.contains(old_rel)) {
            const auto old_work_utf8 = JoinRelPath(work_dir_utf8, old_rel);
            if (!work_vfs.CloseFilesUnderPath(old_work_utf8)) {
                writeback_failed->store(true);
                return false;
            }
            if (!EnsureWorkDirAndParentsLocked(ExtractParentRel(new_rel))) {
                return false;
            }
            if (!FS::RenameFile(WorkTargetPath(old_rel), WorkTargetPath(new_rel))) {
                return false;
            }
            staged_files.erase(old_rel);
            staged_files.insert(new_rel);
        } else {
            if (!EnsureWorkDirAndParentsLocked(ExtractParentRel(new_rel))) {
                return false;
            }
            std::error_code ec;
            std::filesystem::copy_file(FS::NativePath(LiveTargetPath(old_rel)),
                                       FS::NativePath(WorkTargetPath(new_rel)),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                return false;
            }
            staged_files.insert(new_rel);
        }

        if (live_vfs.GetEntryType(JoinRelPath(live_dir_utf8, old_rel)) != VfsEntryType::None) {
            tombstones.insert(old_rel);
        }
        dirty = true;
        ++generation;
        return true;
    }

    void CollectVisibleSubtreeLocked(const std::string& base_rel,
                                     std::vector<std::string>& out_dirs,
                                     std::vector<std::string>& out_files) const {
        for (const auto& [name, type] : GetEntriesForDirLocked(base_rel)) {
            const auto child_rel = JoinRelPath(base_rel, name);
            if (type == VfsEntryType::Directory) {
                out_dirs.push_back(child_rel);
                CollectVisibleSubtreeLocked(child_rel, out_dirs, out_files);
            } else if (type == VfsEntryType::File) {
                out_files.push_back(child_rel);
            }
        }
    }

    bool RenameDirectoryLocked(const std::string& src_rel, const std::string& dest_rel) {
        if (IsCommitLocked()) {
            return false;
        }
        if (src_rel.empty() || dest_rel.empty() || src_rel == dest_rel ||
            IsPathUnderOrEqual(dest_rel, src_rel)) {
            return false;
        }
        if (ResolveEntryTypeLocked(src_rel) != VfsEntryType::Directory ||
            ResolveEntryTypeLocked(dest_rel) != VfsEntryType::None) {
            return false;
        }

        // Flush/close all staged source-subtree handles before copying any staged files.
        if (!work_vfs.CloseFilesUnderPath(JoinRelPath(work_dir_utf8, src_rel))) {
            writeback_failed->store(true);
            return false;
        }

        std::vector<std::string> sub_dirs;
        std::vector<std::string> sub_files;
        CollectVisibleSubtreeLocked(src_rel, sub_dirs, sub_files);

        if (!FS::CreateDirs(journal_dir) || !FS::CreateDirs(work_dir)) {
            return false;
        }

        const auto map_dest = [&](const std::string& p) {
            return dest_rel + p.substr(src_rel.size());
        };

        std::set<std::string> dest_dir_set;
        for (const auto& anc : CollectAncestors(dest_rel)) {
            if (staged_files.contains(anc)) {
                return false;
            }
            if (!created_dirs.contains(anc)) {
                dest_dir_set.insert(anc);
            }
        }
        for (const auto& d : sub_dirs) {
            const auto mapped = map_dest(d);
            if (!created_dirs.contains(mapped)) {
                dest_dir_set.insert(mapped);
            }
        }
        for (const auto& f : sub_files) {
            const auto mapped_parent = ExtractParentRel(map_dest(f));
            for (const auto& anc : CollectAncestors(mapped_parent)) {
                if (staged_files.contains(anc)) {
                    return false;
                }
                if (!created_dirs.contains(anc)) {
                    dest_dir_set.insert(anc);
                }
            }
        }

        std::vector<std::string> created_disk_dirs;
        std::vector<std::filesystem::path> copied_disk_files;
        auto cleanup_private_dest = [&]() {
            std::error_code cleanup_ec;
            for (const auto& path : copied_disk_files) {
                std::filesystem::remove(FS::NativePath(path), cleanup_ec);
            }
            for (const auto& d : SortPathsDeepestFirst(created_disk_dirs)) {
                std::filesystem::remove(FS::NativePath(WorkTargetPath(d)), cleanup_ec);
            }
        };

        // Build destination privately on disk without exposing partial changes in the overlay.
        for (const auto& d : dest_dir_set) {
            const auto disk_dir = WorkTargetPath(d);
            std::error_code dir_ec;
            const bool existed = std::filesystem::exists(FS::NativePath(disk_dir), dir_ec);
            if (dir_ec || (!existed && !FS::CreateDirs(disk_dir))) {
                cleanup_private_dest();
                return false;
            }
            if (!existed) {
                created_disk_dirs.push_back(d);
            }
        }

        std::vector<std::string> staged_dest_files;
        staged_dest_files.reserve(sub_files.size());
        for (const auto& f : sub_files) {
            const auto new_f = map_dest(f);
            const auto src_path = staged_files.contains(f) ? WorkTargetPath(f) : LiveTargetPath(f);
            const auto dst_path = WorkTargetPath(new_f);
            std::error_code ec;
            std::filesystem::copy_file(FS::NativePath(src_path), FS::NativePath(dst_path),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                cleanup_private_dest();
                return false;
            }
            copied_disk_files.push_back(dst_path);
            staged_dest_files.push_back(new_f);
        }

        for (const auto& d : dest_dir_set) {
            created_dirs.insert(d);
        }
        for (const auto& new_f : staged_dest_files) {
            staged_files.insert(new_f);
        }

        return DeleteDirRecursiveLocked(src_rel);
    }

    Result PrepareCommitLocked(u64 owner_id, std::string_view decision_path) {
        if (owner_id == 0) {
            return ResultInvalidArgument;
        }
        if (writeback_failed->load()) {
            return ResultUnknown;
        }
        if (recovery_failed) {
            RecoverOnOpenLocked(false);
            if (recovery_failed) {
                return ResultUnknown;
            }
        }
        if (revert_pending) {
            if (!RevertPreparedCommitLocked(prepared_owner_id)) {
                return ResultUnknown;
            }
        }
        if (prepared) {
            return prepared_owner_id == owner_id ? ResultSuccess : ResultTargetLocked;
        }
        if (finalize_cleanup_pending) {
            return ResultTargetLocked;
        }
        if (!dirty) {
            return ResultSuccess;
        }

        bool close_ok = work_vfs.CloseFilesUnderPath(work_dir_utf8);

        std::set<std::string> affected_set;
        affected_set.insert(staged_files.begin(), staged_files.end());
        affected_set.insert(tombstones.begin(), tombstones.end());
        affected_set.insert(created_dirs.begin(), created_dirs.end());
        std::vector<std::string> affected_paths(affected_set.begin(), affected_set.end());

        close_ok = CloseLiveHandlesForPathsLocked(affected_paths) && close_ok;
        if (!close_ok) {
            writeback_failed->store(true);
            return ResultUnknown;
        }

        std::error_code ec;
        if (!FS::CreateDirs(journal_dir)) {
            return ResultUnknown;
        }

        std::vector<std::string> files_to_backup;
        std::vector<std::string> files_to_remove;
        std::vector<std::string> dirs_to_remove;
        std::vector<std::string> files_to_create;
        std::set<std::string> dirs_to_create_set(created_dirs.begin(), created_dirs.end());

        for (const auto& f : staged_files) {
            for (const auto& anc : CollectAncestors(ExtractParentRel(f))) {
                dirs_to_create_set.insert(anc);
            }
            const auto native_live_target = FS::NativePath(LiveTargetPath(f));
            if (std::filesystem::is_regular_file(native_live_target, ec)) {
                files_to_backup.push_back(f);
            } else {
                files_to_create.push_back(f);
                if (std::filesystem::is_directory(native_live_target, ec)) {
                    dirs_to_remove.push_back(f);
                }
            }
        }

        for (const auto& t : tombstones) {
            if (staged_files.contains(t) || created_dirs.contains(t)) {
                continue;
            }
            const auto native_live_target = FS::NativePath(LiveTargetPath(t));
            if (std::filesystem::is_regular_file(native_live_target, ec)) {
                files_to_backup.push_back(t);
                files_to_remove.push_back(t);
            } else if (std::filesystem::is_directory(native_live_target, ec)) {
                dirs_to_remove.push_back(t);
            }
        }

        for (const auto& d : created_dirs) {
            const auto native_live_target = FS::NativePath(LiveTargetPath(d));
            if (std::filesystem::is_regular_file(native_live_target, ec)) {
                files_to_backup.push_back(d);
                files_to_remove.push_back(d);
            }
        }

        std::sort(files_to_backup.begin(), files_to_backup.end());
        files_to_backup.erase(std::unique(files_to_backup.begin(), files_to_backup.end()),
                              files_to_backup.end());

        FS::RemoveDirRecursively(prev_dir);
        std::set<std::filesystem::path> prev_dirs_to_sync;
        if (!files_to_backup.empty()) {
            prev_dirs_to_sync.insert(journal_dir);
            prev_dirs_to_sync.insert(prev_dir);
        }
        for (const auto& rel : files_to_backup) {
            const auto src = LiveTargetPath(rel);
            const auto dst = prev_dir / FS::ToU8String(rel);
            if (!FS::CreateParentDirs(dst)) {
                FS::RemoveDirRecursively(prev_dir);
                return ResultUnknown;
            }
            std::filesystem::copy_file(FS::NativePath(src), FS::NativePath(dst),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec || !SyncFilePath(dst)) {
                FS::RemoveDirRecursively(prev_dir);
                return ResultUnknown;
            }
            for (auto p = dst.parent_path(); !p.empty() && p != prev_dir && p != journal_dir;
                 p = p.parent_path()) {
                prev_dirs_to_sync.insert(p);
            }
        }
        if (!SyncDirectorySet(prev_dirs_to_sync)) {
            FS::RemoveDirRecursively(prev_dir);
            return ResultUnknown;
        }

        std::vector<std::string> dirs_to_create;
        for (const auto& d : dirs_to_create_set) {
            if (!std::filesystem::is_directory(FS::NativePath(LiveTargetPath(d)), ec)) {
                dirs_to_create.push_back(d);
            }
        }

        // Write crash-recovery manifest atomically and durably before mutating live_dir.
        {
            nlohmann::json manifest;
            manifest["version"] = 2;
            manifest["tx_id"] = owner_id;
            if (!decision_path.empty()) {
                manifest["decision_file"] = std::string{decision_path};
            }
            manifest["prev_files"] = files_to_backup;
            manifest["created_files"] = files_to_create;
            manifest["created_dirs"] = dirs_to_create;
            manifest["removed_dirs"] = dirs_to_remove;

            const auto tmp_marker = journal_dir / FS::ToU8String(
                FS::PathToUTF8String(committing_marker.filename()) + ".tmp");
            const auto native_tmp_marker = FS::NativePath(tmp_marker);
            const auto native_committing_marker = FS::NativePath(committing_marker);
            {
                FS::IOFile marker{tmp_marker, FS::FileAccessMode::Write};
                const auto dumped =
                    manifest.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
                if (!marker.IsOpen() || marker.WriteString(dumped) != dumped.size() ||
                    !marker.Commit() || !marker.Close()) {
                    std::filesystem::remove(native_tmp_marker, ec);
                    FS::RemoveDirRecursively(prev_dir);
                    return ResultUnknown;
                }
            }
            ec = live_vfs.ReplaceFileContents(tmp_marker, committing_marker);
            const bool parent_synced = journal_dir.parent_path().empty() ||
                                       SyncDirectoryPath(journal_dir.parent_path());
            if (ec || !SyncFilePath(committing_marker) || !SyncDirectoryPath(journal_dir) ||
                !parent_synced) {
                std::error_code cleanup_ec;
                std::filesystem::remove(native_tmp_marker, cleanup_ec);
                const bool marker_present =
                    !ec || std::filesystem::exists(native_committing_marker, cleanup_ec);
                bool cleanup_ok = !cleanup_ec;
                if (marker_present && cleanup_ok) {
                    const bool removed =
                        std::filesystem::remove(native_committing_marker, cleanup_ec);
                    cleanup_ok =
                        (removed ||
                         !std::filesystem::exists(native_committing_marker, cleanup_ec)) &&
                        !cleanup_ec && SyncDirectoryPath(journal_dir);
                }
                if (cleanup_ok) {
                    FS::RemoveDirRecursively(prev_dir);
                } else {
                    marker_sync_pending = marker_present;
                    recovery_failed = true;
                }
                return ResultUnknown;
            }
        }

        std::vector<std::string> applied_prev_files;
        std::vector<std::string> applied_created_files;
        std::vector<std::string> applied_created_dirs;
        std::vector<std::string> applied_removed_dirs;
        std::set<std::filesystem::path> live_dirs_to_sync;
        live_dirs_to_sync.insert(live_dir);

        auto rollback_partial = [&]() {
            CloseLiveHandlesForPathsLocked(affected_paths);
            if (!RestoreLiveFromBackupLocked(applied_created_files, applied_created_dirs,
                                             applied_removed_dirs, applied_prev_files, true)) {
                LOG_ERROR(Service_FS,
                          "Partial commit rollback failed for {}; retaining journal",
                          live_dir_utf8);
                recovery_failed = true;
            }
        };

        if (!FS::CreateDirs(live_dir)) {
            rollback_partial();
            return ResultUnknown;
        }

        // 1. Remove tombstoned/replaced files.
        for (const auto& rel : files_to_remove) {
            const auto target = LiveTargetPath(rel);
            if (!FS::RemoveFile(target, ec)) {
                rollback_partial();
                return ResultUnknown;
            }
            live_dirs_to_sync.insert(target.parent_path());
            applied_prev_files.push_back(rel);
        }

        // 2. Remove dirs replaced by staged files (if any).
        for (const auto& d : SortPathsDeepestFirst(dirs_to_remove)) {
            const auto target = LiveTargetPath(d);
            const auto native_target = FS::NativePath(target);
            if (std::filesystem::is_directory(native_target, ec) && !ec) {
                if (!std::filesystem::remove(native_target, ec) || ec) {
                    rollback_partial();
                    return ResultUnknown;
                }
                live_dirs_to_sync.erase(target);
                live_dirs_to_sync.insert(target.parent_path());
                applied_removed_dirs.push_back(d);
            }
        }

        // 3. Create new directories.
        for (const auto& d : dirs_to_create) {
            const auto target = LiveTargetPath(d);
            if (!FS::CreateDirs(target)) {
                rollback_partial();
                return ResultUnknown;
            }
            live_dirs_to_sync.insert(target);
            live_dirs_to_sync.insert(target.parent_path());
            applied_created_dirs.push_back(d);
        }

        // 4. Atomically publish each staged file via stage_tmp in journal_dir (same parent volume).
        const auto backup_set =
            std::set<std::string>(files_to_backup.begin(), files_to_backup.end());
        const auto native_stage_tmp = FS::NativePath(stage_tmp_file);
        for (const auto& rel : staged_files) {
            const auto src = WorkTargetPath(rel);
            const auto dst = LiveTargetPath(rel);
            if (!FS::CreateParentDirs(dst)) {
                rollback_partial();
                return ResultUnknown;
            }
            if (ShouldInjectFault(SaveJournalFaultPoint::PublishStageCopy, rel)) {
                rollback_partial();
                return ResultUnknown;
            }
            std::filesystem::copy_file(FS::NativePath(src), native_stage_tmp,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                rollback_partial();
                return ResultUnknown;
            }
            if (!SyncFilePath(stage_tmp_file)) {
                std::filesystem::remove(native_stage_tmp, ec);
                rollback_partial();
                return ResultUnknown;
            }
            if (ShouldInjectFault(SaveJournalFaultPoint::PublishReplace, rel)) {
                std::filesystem::remove(native_stage_tmp, ec);
                rollback_partial();
                return ResultUnknown;
            }
            ec = live_vfs.ReplaceFileContents(stage_tmp_file, dst);
            if (ec) {
                rollback_partial();
                return ResultUnknown;
            }
            if (backup_set.contains(rel)) {
                applied_prev_files.push_back(rel);
            } else {
                applied_created_files.push_back(rel);
            }
            if (!SyncFilePath(dst)) {
                rollback_partial();
                return ResultUnknown;
            }
            live_dirs_to_sync.insert(dst.parent_path());
        }

        if (!SyncDirectorySet(live_dirs_to_sync)) {
            rollback_partial();
            return ResultUnknown;
        }

        prepared_prev_files = std::move(applied_prev_files);
        prepared_created_files = std::move(applied_created_files);
        prepared_created_dirs = std::move(applied_created_dirs);
        prepared_removed_dirs = std::move(applied_removed_dirs);
        prepared_owner_id = owner_id;
        prepared_decision_file =
            decision_path.empty() ? std::filesystem::path{}
                                  : std::filesystem::path{FS::ToU8String(decision_path)};
        prepared_by_multi_commit = !decision_path.empty();
        prepared = true;
        revert_pending = false;
        revert_cleanup_pending = false;
        return ResultSuccess;
    }

    Result FinalizeCommitLocked(u64 owner_id) {
        if (recovery_failed) {
            return ResultUnknown;
        }
        if (!prepared && !finalize_cleanup_pending) {
            return ResultSuccess;
        }
        if (prepared_owner_id != owner_id || revert_pending) {
            return ResultTargetLocked;
        }
        std::error_code ec;
        std::filesystem::remove(FS::NativePath(stage_tmp_file), ec);
        if (ec) {
            return ResultUnknown;
        }
        if (!finalize_cleanup_pending) {
            if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
                return ResultUnknown;
            }
            const auto native_committing = FS::NativePath(committing_marker);
            const bool marker_exists = std::filesystem::exists(native_committing, ec);
            if (ec) {
                return ResultUnknown;
            }
            if (marker_exists) {
                if (!std::filesystem::remove(native_committing, ec) || ec) {
                    LOG_ERROR(Service_FS, "Failed to remove save commit marker {}: {}",
                              PathToForwardUTF8(committing_marker), ec.message());
                    return ResultUnknown;
                }
                marker_sync_pending = true;
            }
            // Marker removal has occurred (or marker was already absent): enter finalize-only
            // state immediately so rollback cannot run even if journal_dir sync or backup cleanup
            // fails below.
            prepared = false;
            revert_pending = false;
            revert_cleanup_pending = false;
            finalize_cleanup_pending = true;
            prepared_prev_files.clear();
            prepared_created_files.clear();
            prepared_created_dirs.clear();
            prepared_removed_dirs.clear();
        }
        const bool prev_exists = std::filesystem::exists(FS::NativePath(prev_dir), ec);
        if (ec) {
            return ResultUnknown;
        }
        if (marker_sync_pending || prev_exists) {
            if (!SyncDirectoryPath(journal_dir)) {
                return ResultUnknown;
            }
            marker_sync_pending = false;
        }
        if (prev_exists &&
            (ShouldInjectFault(SaveJournalFaultPoint::RemoveBackupDir, {}) ||
             !FS::RemoveDirRecursively(prev_dir))) {
            return ResultUnknown;
        }
        work_vfs.CloseFilesUnderPath(work_dir_utf8);
        FS::RemoveDirRecursively(work_dir);

        staged_files.clear();
        tombstones.clear();
        created_dirs.clear();
        prepared_prev_files.clear();
        prepared_created_files.clear();
        prepared_created_dirs.clear();
        prepared_removed_dirs.clear();

        prepared = false;
        finalize_cleanup_pending = false;
        revert_pending = false;
        revert_cleanup_pending = false;
        prepared_by_multi_commit = false;
        prepared_owner_id = 0;
        pending_direct_commit_owner = 0;
        prepared_decision_file.clear();
        dirty = false;
        ++generation;
        CleanupEmptyJournalDir(journal_dir);
        return ResultSuccess;
    }

    bool RevertPreparedCommitLocked(u64 owner_id) {
        if (finalize_cleanup_pending) {
            return false;
        }
        if (!prepared) {
            return true;
        }
        if (prepared_owner_id != owner_id) {
            return false;
        }
        revert_pending = true;
        if (!revert_cleanup_pending) {
            std::set<std::string> affected_set;
            affected_set.insert(prepared_prev_files.begin(), prepared_prev_files.end());
            affected_set.insert(prepared_created_files.begin(), prepared_created_files.end());
            std::vector<std::string> affected_paths(affected_set.begin(), affected_set.end());
            CloseLiveHandlesForPathsLocked(affected_paths);

            if (!RestoreLiveFromBackupLocked(prepared_created_files, prepared_created_dirs,
                                             prepared_removed_dirs, prepared_prev_files, false)) {
                LOG_ERROR(Service_FS,
                          "Failed to revert prepared commit for {}; retaining journal",
                          live_dir_utf8);
                return false;
            }
            revert_cleanup_pending = true;
            prepared_prev_files.clear();
            prepared_created_files.clear();
            prepared_created_dirs.clear();
            prepared_removed_dirs.clear();
        }
        if (!CleanupCommitMarkerAndBackupLocked()) {
            LOG_ERROR(Service_FS,
                      "Failed to clean up journal after reverting {}; retaining journal",
                      live_dir_utf8);
            return false;
        }

        prepared = false;
        revert_pending = false;
        revert_cleanup_pending = false;
        prepared_by_multi_commit = false;
        prepared_owner_id = 0;
        pending_direct_commit_owner = 0;
        prepared_decision_file.clear();
        ++generation;
        CleanupEmptyJournalDir(journal_dir);
        return true;
    }

    struct MultiCommitFinalizeResult {
        bool ok{false};
        bool finalized{false};
        std::filesystem::path committed_dir;
        SaveTransactionMeta committed_meta{};
    };

    MultiCommitFinalizeResult TryFinalizeCommittedMultiCommitLocked() {
        if (!prepared && !finalize_cleanup_pending) {
            return {.ok = true, .finalized = false};
        }
        if (!prepared_by_multi_commit || prepared_decision_file.empty()) {
            return {.ok = false, .finalized = false};
        }
        std::vector<std::string> decision_markers;
        const auto status =
            InspectMultiCommitDecision(prepared_decision_file, prepared_owner_id, decision_markers);
        if (!finalize_cleanup_pending && status != CommitDecisionStatus::Committed) {
            return {.ok = false, .finalized = false};
        }
        const auto decision_path = prepared_decision_file;
        if (FinalizeCommitLocked(prepared_owner_id) != ResultSuccess) {
            return {.ok = false, .finalized = false};
        }
        if (status == CommitDecisionStatus::Committed) {
            CleanupDecisionFileIfAllRecovered(decision_path, decision_markers);
        }
        return {
            .ok = true,
            .finalized = true,
            .committed_dir = live_dir,
            .committed_meta = meta,
        };
    }
};

namespace {

std::mutex g_state_registry_mutex;
std::unordered_map<std::string, std::weak_ptr<TransactionalSaveDirectory::TransactionState>>
    g_state_registry;

class TransactionalSaveFile final : public VfsFile {
public:
    TransactionalSaveFile(std::shared_ptr<TransactionalSaveDirectory::TransactionState> state_,
                          std::string rel_path_, OpenMode perms_)
        : state(std::move(state_)), rel_path(std::move(rel_path_)), perms(perms_) {}

    ~TransactionalSaveFile() override = default;

    std::string GetName() const override {
        std::scoped_lock lk{state->mutex};
        return std::string{ExtractLeafName(rel_path)};
    }

    std::size_t GetSize() const override {
        std::scoped_lock lk{state->mutex};
        auto file = ResolveFileLocked(false);
        return file ? file->GetSize() : 0;
    }

    std::size_t GetHeldSizeInRange(std::size_t offset, std::size_t length) const override {
        std::scoped_lock lk{state->mutex};
        auto file = ResolveFileLocked(false);
        return file ? file->GetHeldSizeInRange(offset, length) : 0;
    }

    bool Resize(std::size_t new_size) override {
        if (!IsWritable()) {
            return false;
        }
        std::scoped_lock lk{state->mutex};
        if (!state->MaterializeFileForWriteLocked(rel_path, true)) {
            return false;
        }
        auto file = ResolveFileLocked(true);
        return file ? file->Resize(new_size) : false;
    }

    VirtualDir GetContainingDirectory() const override {
        std::scoped_lock lk{state->mutex};
        return std::make_shared<TransactionalSaveDirectory>(state, ExtractParentRel(rel_path),
                                                            perms);
    }

    bool IsWritable() const override {
        return True(perms & OpenMode::Write);
    }

    bool IsReadable() const override {
        return True(perms & OpenMode::Read);
    }

    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        if (!IsReadable()) {
            return 0;
        }
        std::scoped_lock lk{state->mutex};
        auto file = ResolveFileLocked(false);
        return file ? file->Read(data, length, offset) : 0;
    }

    std::size_t Write(const u8* data, std::size_t length, std::size_t offset) override {
        if (!IsWritable()) {
            return 0;
        }
        std::scoped_lock lk{state->mutex};
        if (!state->MaterializeFileForWriteLocked(rel_path, true)) {
            return 0;
        }
        auto file = ResolveFileLocked(true);
        return file ? file->Write(data, length, offset) : 0;
    }

    bool Flush() override {
        if (!IsWritable()) {
            return true;
        }
        std::scoped_lock lk{state->mutex};
        if (cached_file && cached_generation == state->generation && cached_is_work) {
            return cached_file->Flush();
        }
        return !state->writeback_failed->load();
    }

    bool Rename(std::string_view name) override {
        if (!IsWritable() || !IsSingleEntryName(name)) {
            return false;
        }
        const auto new_rel = JoinRelPath(ExtractParentRel(rel_path), name);
        std::scoped_lock lk{state->mutex};
        if (!state->RenameFileLocked(rel_path, new_rel)) {
            return false;
        }
        rel_path = new_rel;
        cached_file.reset();
        cached_is_work = false;
        return true;
    }

    std::string GetFullPath() const override {
        std::scoped_lock lk{state->mutex};
        if (state->staged_files.contains(rel_path)) {
            return JoinRelPath(state->work_dir_utf8, rel_path);
        }
        return JoinRelPath(state->live_dir_utf8, rel_path);
    }

private:
    VirtualFile ResolveFileLocked(bool for_write) const {
        if (!cached_file || cached_generation != state->generation ||
            (for_write && !cached_is_work)) {
            if (state->staged_files.contains(rel_path)) {
                cached_file = state->work_vfs.OpenFile(
                    JoinRelPath(state->work_dir_utf8, rel_path), perms);
                cached_is_work = true;
            } else if (!for_write && state->ResolveEntryTypeLocked(rel_path) == VfsEntryType::File) {
                cached_file = state->live_vfs.OpenFile(
                    JoinRelPath(state->live_dir_utf8, rel_path), OpenMode::Read);
                cached_is_work = false;
            } else {
                cached_file.reset();
                cached_is_work = false;
            }
            cached_generation = state->generation;
        }
        return cached_file;
    }

    std::shared_ptr<TransactionalSaveDirectory::TransactionState> state;
    std::string rel_path;
    OpenMode perms;
    mutable VirtualFile cached_file;
    mutable bool cached_is_work{false};
    mutable u64 cached_generation{UINT64_MAX};
};

} // Anonymous namespace

std::shared_ptr<TransactionalSaveDirectory> TransactionalSaveDirectory::Create(
    const std::filesystem::path& live_dir, RealVfsFilesystem* backing_vfs,
    SaveTransactionMeta meta, OpenMode open_perms) {
    const auto canonical = NormalizeLiveDirPath(live_dir);
    const auto key = PathToForwardUTF8(canonical);

    std::optional<std::pair<std::filesystem::path, SaveTransactionMeta>> notify_commit;
    std::shared_ptr<TransactionState> tx_state;
    {
        std::scoped_lock lk{g_state_registry_mutex};
        std::erase_if(g_state_registry, [](const auto& kv) { return kv.second.expired(); });
        if (const auto it = g_state_registry.find(key); it != g_state_registry.end()) {
            tx_state = it->second.lock();
        }
        if (!tx_state) {
            tx_state = std::make_shared<TransactionState>(canonical, backing_vfs, std::move(meta));
            g_state_registry[key] = tx_state;
        } else {
            std::scoped_lock state_lk{tx_state->mutex};
            if (backing_vfs != nullptr && tx_state->backing_vfs == nullptr) {
                tx_state->backing_vfs = backing_vfs;
            }
            if (tx_state->meta.program_id == 0 && meta.program_id != 0) {
                tx_state->meta = meta;
            }
            if (tx_state->recovery_failed) {
                if (tx_state->RecoverOnOpenLocked(false)) {
                    notify_commit.emplace(tx_state->live_dir, tx_state->meta);
                }
            }
            if (!tx_state->recovery_failed &&
                (tx_state->prepared || tx_state->finalize_cleanup_pending) &&
                tx_state->prepared_by_multi_commit) {
                const auto fin = tx_state->TryFinalizeCommittedMultiCommitLocked();
                if (fin.finalized) {
                    notify_commit.emplace(fin.committed_dir, fin.committed_meta);
                }
            }
        }
    }

    if (notify_commit) {
        InvokePostCommitCallback(notify_commit->first, notify_commit->second);
    }

    return std::make_shared<TransactionalSaveDirectory>(std::move(tx_state), std::string{},
                                                        open_perms);
}

bool TransactionalSaveDirectory::RecoverPendingJournal(const std::filesystem::path& live_dir,
                                                       RealVfsFilesystem* backing_vfs) {
    const auto canonical = NormalizeLiveDirPath(live_dir);
    const auto key = PathToForwardUTF8(canonical);

    std::optional<std::pair<std::filesystem::path, SaveTransactionMeta>> notify_commit;
    bool found_existing = false;
    bool existing_result = false;
    {
        std::scoped_lock lk{g_state_registry_mutex};
        std::erase_if(g_state_registry, [](const auto& kv) { return kv.second.expired(); });
        if (const auto it = g_state_registry.find(key); it != g_state_registry.end()) {
            if (auto existing = it->second.lock()) {
                found_existing = true;
                std::scoped_lock state_lk{existing->mutex};
                if (existing->recovery_failed) {
                    if (existing->RecoverOnOpenLocked(false)) {
                        notify_commit.emplace(existing->live_dir, existing->meta);
                    }
                }
                if (existing->recovery_failed) {
                    existing_result = false;
                } else if (existing->prepared || existing->finalize_cleanup_pending) {
                    if (existing->finalize_cleanup_pending && !existing->prepared_by_multi_commit &&
                        existing->pending_direct_commit_owner != 0) {
                        if (existing->FinalizeCommitLocked(
                                existing->pending_direct_commit_owner) == ResultSuccess) {
                            notify_commit.emplace(existing->live_dir, existing->meta);
                        }
                        existing_result = !existing->finalize_cleanup_pending;
                    } else {
                        const auto fin = existing->TryFinalizeCommittedMultiCommitLocked();
                        if (fin.finalized) {
                            notify_commit.emplace(fin.committed_dir, fin.committed_meta);
                        }
                        existing_result =
                            fin.ok && !existing->prepared && !existing->finalize_cleanup_pending;
                    }
                } else {
                    existing_result = true;
                }
            }
        }
    }

    if (notify_commit) {
        InvokePostCommitCallback(notify_commit->first, notify_commit->second);
    }
    if (found_existing) {
        return existing_result;
    }

    const auto parent = canonical.parent_path();
    const auto leaf = FS::PathToUTF8String(canonical.filename());
    const auto journal_dir = parent / ".lichii_save_journal";
    const std::array<std::filesystem::path, 5> probes{
        journal_dir / FS::ToU8String(leaf + ".committing"),
        journal_dir / FS::ToU8String(leaf + ".prev"),
        journal_dir / FS::ToU8String(leaf + ".work"),
        journal_dir / FS::ToU8String(leaf + ".stage_tmp"),
        journal_dir / FS::ToU8String(leaf + ".prev_sync_pending"),
    };
    bool has_pending = false;
    for (const auto& probe : probes) {
        std::error_code ec;
        const bool exists = std::filesystem::exists(FS::NativePath(probe), ec);
        if (ec) {
            LOG_ERROR(Service_FS, "Failed to probe save journal {}: {}",
                      PathToForwardUTF8(probe), ec.message());
            return false;
        }
        if (exists) {
            has_pending = true;
            break;
        }
    }
    if (!has_pending) {
        return true;
    }

    TransactionState recovery_state{canonical, backing_vfs, {}};
    return !recovery_state.recovery_failed;
}

TransactionalSaveDirectory::TransactionalSaveDirectory(std::shared_ptr<TransactionState> state_,
                                                       std::string rel_path_, OpenMode perms_)
    : state(std::move(state_)), rel_path(std::move(rel_path_)), perms(perms_) {}

TransactionalSaveDirectory::~TransactionalSaveDirectory() = default;

std::shared_ptr<const std::atomic_bool> TransactionalSaveDirectory::WatchWritebackErrors() {
    std::scoped_lock lk{state->mutex};
    return state->writeback_failed;
}

VirtualFile TransactionalSaveDirectory::GetFileRelative(std::string_view relative_path) const {
    const auto resolved = ResolveRelativePath(rel_path, relative_path);
    if (!resolved || resolved->empty()) {
        return nullptr;
    }
    std::scoped_lock lk{state->mutex};
    if (state->ResolveEntryTypeLocked(*resolved) != VfsEntryType::File) {
        return nullptr;
    }
    return std::make_shared<TransactionalSaveFile>(state, *resolved, perms);
}

VirtualDir TransactionalSaveDirectory::GetDirectoryRelative(std::string_view relative_path) const {
    const auto resolved = ResolveRelativePath(rel_path, relative_path);
    if (!resolved) {
        return nullptr;
    }
    std::scoped_lock lk{state->mutex};
    if (state->IsCommitLocked()) {
        return nullptr;
    }
    if (state->ResolveEntryTypeLocked(*resolved) != VfsEntryType::Directory) {
        return nullptr;
    }
    return std::make_shared<TransactionalSaveDirectory>(state, *resolved, perms);
}

VirtualFile TransactionalSaveDirectory::GetFile(std::string_view name) const {
    return GetFileRelative(name);
}

VirtualDir TransactionalSaveDirectory::GetSubdirectory(std::string_view name) const {
    return GetDirectoryRelative(name);
}

VirtualFile TransactionalSaveDirectory::CreateFileRelative(std::string_view relative_path) {
    if (!IsWritable()) {
        return nullptr;
    }
    const auto resolved = ResolveRelativePath(rel_path, relative_path);
    if (!resolved || resolved->empty()) {
        return nullptr;
    }
    std::scoped_lock lk{state->mutex};
    if (state->IsCommitLocked()) {
        return nullptr;
    }
    if (state->ResolveEntryTypeLocked(*resolved) == VfsEntryType::Directory) {
        return nullptr;
    }
    if (!state->EnsureWorkDirAndParentsLocked(ExtractParentRel(*resolved))) {
        return nullptr;
    }
    const auto work_file_utf8 = JoinRelPath(state->work_dir_utf8, *resolved);
    state->work_vfs.CloseFilesUnderPath(work_file_utf8);
    if (!state->work_vfs.CreateFile(work_file_utf8, perms)) {
        return nullptr;
    }
    state->staged_files.insert(*resolved);
    state->dirty = true;
    ++state->generation;
    return std::make_shared<TransactionalSaveFile>(state, *resolved, perms);
}

VirtualDir TransactionalSaveDirectory::CreateDirectoryRelative(std::string_view relative_path) {
    if (!IsWritable()) {
        return nullptr;
    }
    const auto resolved = ResolveRelativePath(rel_path, relative_path);
    if (!resolved) {
        return nullptr;
    }
    if (resolved->empty()) {
        return std::make_shared<TransactionalSaveDirectory>(state, std::string{}, perms);
    }
    std::scoped_lock lk{state->mutex};
    if (state->IsCommitLocked()) {
        return nullptr;
    }
    if (state->ResolveEntryTypeLocked(*resolved) == VfsEntryType::File) {
        return nullptr;
    }
    if (!state->EnsureWorkDirAndParentsLocked(*resolved)) {
        return nullptr;
    }
    state->dirty = true;
    ++state->generation;
    return std::make_shared<TransactionalSaveDirectory>(state, *resolved, perms);
}

bool TransactionalSaveDirectory::DeleteSubdirectoryRecursive(std::string_view name) {
    if (!IsWritable()) {
        return false;
    }
    const auto resolved = ResolveRelativePath(rel_path, name);
    if (!resolved || resolved->empty()) {
        return false;
    }
    std::scoped_lock lk{state->mutex};
    return state->DeleteDirRecursiveLocked(*resolved);
}

bool TransactionalSaveDirectory::CleanSubdirectoryRecursive(std::string_view name) {
    if (!IsWritable()) {
        return false;
    }
    const auto resolved = ResolveRelativePath(rel_path, name);
    if (!resolved || resolved->empty()) {
        return false;
    }
    std::scoped_lock lk{state->mutex};
    if (state->IsCommitLocked()) {
        return false;
    }
    if (state->ResolveEntryTypeLocked(*resolved) != VfsEntryType::Directory) {
        return false;
    }
    if (!state->DeleteDirRecursiveLocked(*resolved)) {
        return false;
    }
    if (!state->EnsureWorkDirAndParentsLocked(*resolved)) {
        return false;
    }
    state->dirty = true;
    ++state->generation;
    return true;
}

std::vector<VirtualFile> TransactionalSaveDirectory::GetFiles() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    const auto entries = state->GetEntriesForDirLocked(rel_path);
    std::vector<VirtualFile> out;
    for (const auto& [name, type] : entries) {
        if (type == VfsEntryType::File) {
            out.emplace_back(
                std::make_shared<TransactionalSaveFile>(state, JoinRelPath(rel_path, name), perms));
        }
    }
    return out;
}

FileTimeStampRaw TransactionalSaveDirectory::GetFileTimeStamp(std::string_view path) const {
    const auto resolved = ResolveRelativePath(rel_path, path);
    if (!resolved || resolved->empty()) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    if (state->ResolveEntryTypeLocked(*resolved) == VfsEntryType::None) {
        return {};
    }
    if (state->staged_files.contains(*resolved) || state->created_dirs.contains(*resolved)) {
        const auto dir = state->work_vfs.OpenDirectory(state->work_dir_utf8, OpenMode::Read);
        return dir ? dir->GetFileTimeStamp(*resolved) : FileTimeStampRaw{};
    }
    const auto dir = state->live_vfs.OpenDirectory(state->live_dir_utf8, OpenMode::Read);
    return dir ? dir->GetFileTimeStamp(*resolved) : FileTimeStampRaw{};
}

std::vector<VirtualDir> TransactionalSaveDirectory::GetSubdirectories() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    const auto entries = state->GetEntriesForDirLocked(rel_path);
    std::vector<VirtualDir> out;
    for (const auto& [name, type] : entries) {
        if (type == VfsEntryType::Directory) {
            out.emplace_back(std::make_shared<TransactionalSaveDirectory>(
                state, JoinRelPath(rel_path, name), perms));
        }
    }
    return out;
}

bool TransactionalSaveDirectory::IsWritable() const {
    return True(perms & OpenMode::Write);
}

bool TransactionalSaveDirectory::IsReadable() const {
    return True(perms & OpenMode::Read);
}

std::string TransactionalSaveDirectory::GetName() const {
    if (rel_path.empty()) {
        return FS::PathToUTF8String(state->live_dir.filename());
    }
    return std::string{ExtractLeafName(rel_path)};
}

VirtualDir TransactionalSaveDirectory::GetParentDirectory() const {
    if (rel_path.empty()) {
        return nullptr;
    }
    return std::make_shared<TransactionalSaveDirectory>(state, ExtractParentRel(rel_path), perms);
}

VirtualDir TransactionalSaveDirectory::CreateSubdirectory(std::string_view name) {
    return CreateDirectoryRelative(name);
}

VirtualFile TransactionalSaveDirectory::CreateFile(std::string_view name) {
    return CreateFileRelative(name);
}

bool TransactionalSaveDirectory::DeleteSubdirectory(std::string_view name) {
    if (!IsWritable()) {
        return false;
    }
    const auto resolved = ResolveRelativePath(rel_path, name);
    if (!resolved || resolved->empty()) {
        return false;
    }
    std::scoped_lock lk{state->mutex};
    if (state->IsCommitLocked()) {
        return false;
    }
    if (state->ResolveEntryTypeLocked(*resolved) != VfsEntryType::Directory) {
        return false;
    }
    if (!state->GetEntriesForDirLocked(*resolved).empty()) {
        return false;
    }
    state->work_vfs.CloseFilesUnderPath(JoinRelPath(state->work_dir_utf8, *resolved));
    FS::RemoveDir(state->WorkTargetPath(*resolved));
    state->created_dirs.erase(*resolved);
    if (state->live_vfs.GetEntryType(JoinRelPath(state->live_dir_utf8, *resolved)) ==
        VfsEntryType::Directory) {
        state->tombstones.insert(*resolved);
    }
    state->dirty = true;
    ++state->generation;
    return true;
}

bool TransactionalSaveDirectory::DeleteFile(std::string_view name) {
    return DeleteFileWithResult(name).IsSuccess();
}

Result TransactionalSaveDirectory::DeleteFileWithResult(std::string_view name) {
    if (!IsWritable()) {
        return ResultPermissionDenied;
    }
    const auto resolved = ResolveRelativePath(rel_path, name);
    if (!resolved || resolved->empty()) {
        return ResultInvalidPath;
    }
    std::scoped_lock lk{state->mutex};
    if (state->IsCommitLocked()) {
        return ResultTargetLocked;
    }
    const auto type = state->ResolveEntryTypeLocked(*resolved);
    if (type == VfsEntryType::Directory) {
        return ResultInvalidPath;
    }
    if (type == VfsEntryType::None) {
        return ResultSuccess;
    }
    if (state->staged_files.contains(*resolved)) {
        state->work_vfs.CloseFilesUnderPath(JoinRelPath(state->work_dir_utf8, *resolved));
        FS::RemoveFile(state->WorkTargetPath(*resolved));
        state->staged_files.erase(*resolved);
    }
    if (state->live_vfs.GetEntryType(JoinRelPath(state->live_dir_utf8, *resolved)) ==
        VfsEntryType::File) {
        state->tombstones.insert(*resolved);
    }
    state->dirty = true;
    ++state->generation;
    return ResultSuccess;
}

bool TransactionalSaveDirectory::Rename(std::string_view name) {
    if (!IsWritable() || rel_path.empty() || !IsSingleEntryName(name)) {
        return false;
    }
    const auto new_rel = JoinRelPath(ExtractParentRel(rel_path), name);
    std::scoped_lock lk{state->mutex};
    if (!state->RenameDirectoryLocked(rel_path, new_rel)) {
        return false;
    }
    rel_path = new_rel;
    return true;
}

bool TransactionalSaveDirectory::RenameSubdirectory(std::string_view src_path,
                                                      std::string_view dest_path) {
    if (!IsWritable()) {
        return false;
    }
    const auto resolved_src = ResolveRelativePath(rel_path, src_path);
    const auto resolved_dest = ResolveRelativePath(rel_path, dest_path);
    if (!resolved_src || resolved_src->empty() || !resolved_dest || resolved_dest->empty()) {
        return false;
    }
    std::scoped_lock lk{state->mutex};
    return state->RenameDirectoryLocked(*resolved_src, *resolved_dest);
}

std::string TransactionalSaveDirectory::GetFullPath() const {
    std::scoped_lock lk{state->mutex};
    return JoinRelPath(state->live_dir_utf8, rel_path);
}

std::map<std::string, VfsEntryType, std::less<>> TransactionalSaveDirectory::GetEntries() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    return state->GetEntriesForDirLocked(rel_path);
}

Result TransactionalSaveDirectory::CommitDirectory() {
    std::filesystem::path committed_dir;
    SaveTransactionMeta meta;
    bool should_notify = false;
    {
        std::scoped_lock lk{state->mutex};
        if (state->prepared || state->finalize_cleanup_pending) {
            if (state->pending_direct_commit_owner != 0 &&
                state->prepared_owner_id == state->pending_direct_commit_owner &&
                !state->prepared_by_multi_commit) {
                const Result fin =
                    state->FinalizeCommitLocked(state->pending_direct_commit_owner);
                if (fin != ResultSuccess) {
                    return fin;
                }
                committed_dir = state->live_dir;
                meta = state->meta;
                should_notify = true;
            } else if (state->prepared_by_multi_commit &&
                       !state->prepared_decision_file.empty()) {
                std::vector<std::string> decision_markers;
                const auto status = InspectMultiCommitDecision(
                    state->prepared_decision_file, state->prepared_owner_id, decision_markers);
                if (!state->finalize_cleanup_pending && status != CommitDecisionStatus::Committed) {
                    return status == CommitDecisionStatus::Error ? ResultUnknown
                                                                 : ResultTargetLocked;
                }
                const auto decision_path = state->prepared_decision_file;
                const Result fin = state->FinalizeCommitLocked(state->prepared_owner_id);
                if (fin != ResultSuccess) {
                    return fin;
                }
                if (status == CommitDecisionStatus::Committed) {
                    CleanupDecisionFileIfAllRecovered(decision_path, decision_markers);
                }
                committed_dir = state->live_dir;
                meta = state->meta;
                should_notify = true;
            } else {
                return ResultTargetLocked;
            }
        } else {
            state->pending_direct_commit_owner = 0;
            const bool had_dirty = state->dirty;
            const u64 local_owner = AllocateCommitOwnerId();
            const Result prep = state->PrepareCommitLocked(local_owner, {});
            if (prep != ResultSuccess) {
                return prep;
            }
            if (had_dirty) {
                state->pending_direct_commit_owner = local_owner;
                const Result fin = state->FinalizeCommitLocked(local_owner);
                if (fin != ResultSuccess) {
                    return fin;
                }
                committed_dir = state->live_dir;
                meta = state->meta;
                should_notify = true;
            }
        }
    }
    if (should_notify) {
        InvokePostCommitCallback(committed_dir, meta);
    }
    return ResultSuccess;
}

Result TransactionalSaveDirectory::RollbackDirectory() {
    std::scoped_lock lk{state->mutex};
    if (state->finalize_cleanup_pending) {
        return ResultTargetLocked;
    }
    if (state->prepared) {
        if (state->prepared_by_multi_commit ||
            !state->RevertPreparedCommitLocked(state->prepared_owner_id)) {
            return ResultTargetLocked;
        }
    }
    state->pending_direct_commit_owner = 0;
    if (state->recovery_failed) {
        state->RecoverOnOpenLocked(false);
        if (state->recovery_failed) {
            return ResultUnknown;
        }
    }
    state->work_vfs.CloseFilesUnderPath(state->work_dir_utf8);
    FS::RemoveDirRecursively(state->work_dir);
    state->staged_files.clear();
    state->tombstones.clear();
    state->created_dirs.clear();
    state->dirty = false;
    state->writeback_failed->store(false);
    ++state->generation;
    CleanupEmptyJournalDir(state->journal_dir);
    return ResultSuccess;
}

Result TransactionalSaveDirectory::PrepareCommit(u64 owner_id, std::string_view decision_path) {
    std::scoped_lock lk{state->mutex};
    const u64 resolved_owner = owner_id != 0 ? owner_id : AllocateCommitOwnerId();
    return state->PrepareCommitLocked(resolved_owner, decision_path);
}

Result TransactionalSaveDirectory::FinalizeCommit(u64 owner_id) {
    std::filesystem::path committed_dir;
    SaveTransactionMeta meta;
    bool should_notify = false;
    {
        std::scoped_lock lk{state->mutex};
        const bool was_pending = state->prepared || state->finalize_cleanup_pending;
        const Result res = state->FinalizeCommitLocked(owner_id);
        if (res != ResultSuccess) {
            return res;
        }
        if (was_pending) {
            committed_dir = state->live_dir;
            meta = state->meta;
            should_notify = true;
        }
    }
    if (should_notify) {
        InvokePostCommitCallback(committed_dir, meta);
    }
    return ResultSuccess;
}

bool TransactionalSaveDirectory::RevertPreparedCommit(u64 owner_id) {
    std::scoped_lock lk{state->mutex};
    return state->RevertPreparedCommitLocked(owner_id);
}

std::string TransactionalSaveDirectory::GetCommitDecisionPath(u64 owner_id) const {
    return PathToForwardUTF8(state->journal_dir /
                             FS::ToU8String(fmt::format("multi_{:016x}.committed", owner_id)));
}

std::string TransactionalSaveDirectory::GetCommitMarkerPath() const {
    return PathToForwardUTF8(state->committing_marker);
}

Result TransactionalSaveDirectory::RecordCommitDecision(
    u64 owner_id, const std::vector<std::string>& marker_paths) {
    std::scoped_lock lk{state->mutex};
    if (!FS::CreateDirs(state->journal_dir)) {
        return ResultUnknown;
    }
    const auto decision_path =
        state->journal_dir / FS::ToU8String(fmt::format("multi_{:016x}.committed", owner_id));
    const auto tmp_path =
        state->journal_dir / FS::ToU8String(fmt::format("multi_{:016x}.committed.tmp", owner_id));

    nlohmann::json j;
    j["version"] = 1;
    j["tx_id"] = owner_id;
    j["committed"] = true;
    j["markers"] = marker_paths;
    const auto dumped = j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);

    std::error_code ec;
    const auto native_tmp_path = FS::NativePath(tmp_path);
    const auto native_decision_path = FS::NativePath(decision_path);
    {
        FS::IOFile file{tmp_path, FS::FileAccessMode::Write};
        if (!file.IsOpen() || file.WriteString(dumped) != dumped.size() || !file.Commit() ||
            !file.Close()) {
            std::filesystem::remove(native_tmp_path, ec);
            return ResultUnknown;
        }
    }
    ec = state->live_vfs.ReplaceFileContents(tmp_path, decision_path);
    const bool parent_synced = state->journal_dir.parent_path().empty() ||
                               SyncDirectoryPath(state->journal_dir.parent_path());
    if (ec || !SyncFilePath(decision_path) || !SyncDirectoryPath(state->journal_dir) ||
        !parent_synced) {
        std::error_code cleanup_ec;
        std::filesystem::remove(native_tmp_path, cleanup_ec);
        std::filesystem::remove(native_decision_path, cleanup_ec);
        return ResultUnknown;
    }
    return ResultSuccess;
}

void TransactionalSaveDirectory::ClearCommitDecision(u64 owner_id) {
    std::scoped_lock lk{state->mutex};
    const auto decision_path =
        state->journal_dir / FS::ToU8String(fmt::format("multi_{:016x}.committed", owner_id));
    std::error_code ec;
    std::filesystem::remove(FS::NativePath(decision_path), ec);
    CleanupEmptyJournalDir(state->journal_dir);
}

std::filesystem::path TransactionalSaveDirectory::GetLivePath() const {
    std::scoped_lock lk{state->mutex};
    return state->LiveTargetPath(rel_path);
}

bool TransactionalSaveDirectory::IsDirty() const {
    std::scoped_lock lk{state->mutex};
    return state->dirty;
}

bool TransactionalSaveDirectory::HasRecoveryFailed() const {
    std::scoped_lock lk{state->mutex};
    return state->recovery_failed;
}

} // namespace FileSys
