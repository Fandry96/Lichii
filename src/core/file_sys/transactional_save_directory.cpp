// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <optional>
#include <set>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/fs/file.h"
#include "common/fs/fs.h"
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

bool IsMultiCommitCommitted(const std::filesystem::path& decision_path, u64 tx_id,
                            std::vector<std::string>& out_markers) {
    if (decision_path.empty() || tx_id == 0) {
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(decision_path, ec) || ec) {
        return false;
    }
    std::string raw;
    {
        FS::IOFile file{decision_path, FS::FileAccessMode::Read};
        if (!file.IsOpen() || file.GetSize() == 0) {
            return false;
        }
        raw.resize(file.GetSize());
        if (file.ReadSpan(std::span<char>{raw}) != raw.size()) {
            return false;
        }
    }
    const auto j = nlohmann::json::parse(raw, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.value("committed", false) ||
        j.value("tx_id", u64{0}) != tx_id) {
        return false;
    }
    out_markers.clear();
    if (j.contains("markers") && j["markers"].is_array()) {
        for (const auto& item : j["markers"]) {
            if (item.is_string()) {
                out_markers.push_back(item.get<std::string>());
            }
        }
    }
    return true;
}

void CleanupDecisionFileIfAllRecovered(const std::filesystem::path& decision_path,
                                       const std::vector<std::string>& markers) {
    if (decision_path.empty()) {
        return;
    }
    std::error_code ec;
    for (const auto& marker_utf8 : markers) {
        const auto marker_path = std::filesystem::path{FS::ToU8String(marker_utf8)};
        if (std::filesystem::exists(marker_path, ec) || ec) {
            return;
        }
    }
    std::filesystem::remove(decision_path, ec);
}

std::vector<std::string> ExtractStringArray(const nlohmann::json& obj, std::string_view key) {
    std::vector<std::string> out;
    const std::string key_str{key};
    if (obj.contains(key_str) && obj[key_str].is_array()) {
        for (const auto& item : obj[key_str]) {
            if (item.is_string()) {
                out.push_back(item.get<std::string>());
            }
        }
    }
    return out;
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
    auto normalized = std::filesystem::weakly_canonical(path, ec);
    if (ec || normalized.empty()) {
        normalized = path.lexically_normal();
    }
    return FS::RemoveTrailingSeparators(normalized);
}

std::string PathToForwardUTF8(const std::filesystem::path& path) {
    auto out = FS::PathToUTF8String(path);
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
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
    if (std::filesystem::exists(journal_dir, ec) && std::filesystem::is_empty(journal_dir, ec)) {
        std::filesystem::remove(journal_dir, ec);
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

struct TransactionalSaveDirectory::TransactionState {
    std::mutex mutex;
    std::filesystem::path live_dir;
    std::filesystem::path journal_dir;
    std::filesystem::path work_dir;
    std::filesystem::path prev_dir;
    std::filesystem::path committing_marker;
    std::filesystem::path stage_tmp_file;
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
    bool revert_pending{};
    bool recovery_failed{};
    bool prepared_by_multi_commit{};
    u64 prepared_owner_id{};
    std::filesystem::path prepared_decision_file;
    u64 generation{};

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
        live_dir_utf8 = PathToForwardUTF8(live_dir);
        work_dir_utf8 = PathToForwardUTF8(work_dir);

        work_vfs.RegisterWritebackObserver(work_dir_utf8, writeback_failed);
        RecoverOnOpenLocked();
    }

    bool RestoreLiveFromBackupLocked(const std::vector<std::string>& created_files,
                                     const std::vector<std::string>& created_dirs_list,
                                     const std::vector<std::string>& removed_dirs,
                                     const std::vector<std::string>& prev_files,
                                     bool remove_marker_and_prev) {
        std::error_code ec;
        std::filesystem::remove(stage_tmp_file, ec);
        if (ec) {
            return false;
        }

        // 1. Remove newly created files (including files inside created_dirs or replacing dirs).
        for (const auto& rel : created_files) {
            std::filesystem::remove(LiveTargetPath(rel), ec);
            if (ec) {
                return false;
            }
        }

        // 2. Remove replacement created directories deepest-first BEFORE restoring backed-up files.
        for (const auto& rel : SortPathsDeepestFirst(created_dirs_list)) {
            const auto dir_path = LiveTargetPath(rel);
            const bool dir_exists = std::filesystem::exists(dir_path, ec);
            if (ec) {
                return false;
            }
            if (dir_exists) {
                const bool is_dir = std::filesystem::is_directory(dir_path, ec);
                if (ec) {
                    return false;
                }
                if (is_dir && (!std::filesystem::remove(dir_path, ec) || ec)) {
                    return false;
                }
            }
        }

        // 3. Recreate directories removed during prepare.
        for (const auto& rel : removed_dirs) {
            if (!FS::CreateDirs(LiveTargetPath(rel))) {
                return false;
            }
        }

        // 4. Restore backed-up files atomically from prev_dir without consuming prev_dir until done.
        for (const auto& rel : prev_files) {
            const auto backup = prev_dir / FS::ToU8String(rel);
            const auto target = LiveTargetPath(rel);
            const bool backup_exists = std::filesystem::exists(backup, ec);
            if (ec || !backup_exists || !FS::CreateParentDirs(target)) {
                return false;
            }
            std::filesystem::copy_file(backup, stage_tmp_file,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                std::filesystem::remove(stage_tmp_file, ec);
                return false;
            }
            if (ShouldInjectFault(SaveJournalFaultPoint::RestoreReplace, rel)) {
                std::filesystem::remove(stage_tmp_file, ec);
                return false;
            }
            ec = live_vfs.ReplaceFileContents(stage_tmp_file, target);
            if (ec) {
                std::filesystem::remove(stage_tmp_file, ec);
                return false;
            }
        }

        // 5. Remove journal marker and backup only after all restorations succeeded.
        if (remove_marker_and_prev) {
            if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
                return false;
            }
            const bool marker_exists = std::filesystem::exists(committing_marker, ec);
            if (ec) {
                return false;
            }
            if (marker_exists) {
                if (!std::filesystem::remove(committing_marker, ec) || ec) {
                    return false;
                }
            }
            const bool prev_exists = std::filesystem::exists(prev_dir, ec);
            if (ec) {
                return false;
            }
            if (prev_exists && !FS::RemoveDirRecursively(prev_dir)) {
                return false;
            }
        }
        return true;
    }

    void RecoverOnOpenLocked() {
        std::error_code ec;
        std::filesystem::remove(stage_tmp_file, ec);
        std::filesystem::remove(
            journal_dir / FS::ToU8String(FS::PathToUTF8String(committing_marker.filename()) + ".tmp"),
            ec);

        const bool has_committing = std::filesystem::exists(committing_marker, ec);
        if (ec) {
            recovery_failed = true;
            return;
        }
        const bool has_live = std::filesystem::exists(live_dir, ec);
        const bool has_prev = std::filesystem::exists(prev_dir, ec);
        const bool has_work = std::filesystem::exists(work_dir, ec);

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
                return;
            }

            if (!raw_manifest.empty()) {
                const auto j = nlohmann::json::parse(raw_manifest, nullptr, false);
                if (j.is_discarded() || !j.is_object() || j.value("version", 0) != 2) {
                    LOG_ERROR(Service_FS, "Invalid save journal manifest {}",
                              PathToForwardUTF8(committing_marker));
                    recovery_failed = true;
                    return;
                }

                const u64 tx_id = j.value("tx_id", u64{0});
                const std::string decision_utf8 = j.value("decision_file", std::string{});
                std::vector<std::string> decision_markers;
                const std::filesystem::path decision_path =
                    decision_utf8.empty() ? std::filesystem::path{}
                                          : std::filesystem::path{FS::ToU8String(decision_utf8)};

                if (!decision_path.empty() &&
                    IsMultiCommitCommitted(decision_path, tx_id, decision_markers)) {
                    // Shared multi-commit decision was recorded as committed: finalize forward.
                    if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
                        recovery_failed = true;
                        return;
                    }
                    if (!std::filesystem::remove(committing_marker, ec) || ec) {
                        recovery_failed = true;
                        return;
                    }
                    FS::RemoveDirRecursively(prev_dir);
                    work_vfs.CloseFilesUnderPath(work_dir_utf8);
                    FS::RemoveDirRecursively(work_dir);
                    CleanupDecisionFileIfAllRecovered(decision_path, decision_markers);
                    recovery_failed = false;
                    CleanupEmptyJournalDir(journal_dir);
                    return;
                }

                const auto created_files = ExtractStringArray(j, "created_files");
                const auto created_dirs_list = ExtractStringArray(j, "created_dirs");
                const auto removed_dirs = ExtractStringArray(j, "removed_dirs");
                const auto prev_files = ExtractStringArray(j, "prev_files");

                if (!RestoreLiveFromBackupLocked(created_files, created_dirs_list, removed_dirs,
                                                 prev_files, true)) {
                    LOG_ERROR(Service_FS,
                              "Save journal recovery failed for {}; retaining journal",
                              live_dir_utf8);
                    recovery_failed = true;
                    return;
                }

                work_vfs.CloseFilesUnderPath(work_dir_utf8);
                FS::RemoveDirRecursively(work_dir);
                recovery_failed = false;
            } else {
                // Legacy v1 mid-swap marker (empty committing_marker).
                if (!has_live) {
                    if (has_prev) {
                        std::filesystem::rename(prev_dir, live_dir, ec);
                        if (ec) {
                            recovery_failed = true;
                            return;
                        }
                    } else if (has_work) {
                        std::filesystem::rename(work_dir, live_dir, ec);
                        if (ec) {
                            recovery_failed = true;
                            return;
                        }
                    }
                }
                if (!std::filesystem::exists(live_dir, ec) || ec) {
                    recovery_failed = true;
                    return;
                }
                if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
                    recovery_failed = true;
                    return;
                }
                if (!std::filesystem::remove(committing_marker, ec) || ec) {
                    recovery_failed = true;
                    return;
                }
                FS::RemoveDirRecursively(prev_dir);
                work_vfs.CloseFilesUnderPath(work_dir_utf8);
                FS::RemoveDirRecursively(work_dir);
                recovery_failed = false;
            }
        } else {
            if (has_work) {
                work_vfs.CloseFilesUnderPath(work_dir_utf8);
                FS::RemoveDirRecursively(work_dir);
            }
            if (has_prev) {
                if (!has_live) {
                    std::filesystem::rename(prev_dir, live_dir, ec);
                    if (ec) {
                        recovery_failed = true;
                        return;
                    }
                } else {
                    FS::RemoveDirRecursively(prev_dir);
                }
            }
            recovery_failed = false;
        }

        CleanupEmptyJournalDir(journal_dir);
    }

    std::filesystem::path WorkTargetPath(std::string_view rel_path) const {
        if (rel_path.empty()) {
            return work_dir;
        }
        return work_dir / FS::ToU8String(rel_path);
    }

    std::filesystem::path LiveTargetPath(std::string_view rel_path) const {
        if (rel_path.empty()) {
            return live_dir;
        }
        return live_dir / FS::ToU8String(rel_path);
    }

    bool IsAncestorTombstonedLocked(std::string_view rel_path) const {
        if (rel_path.empty()) {
            return false;
        }
        for (const auto& anc : CollectAncestors(rel_path)) {
            if (tombstones.contains(anc)) {
                return true;
            }
        }
        return false;
    }

    VfsEntryType ResolveEntryTypeLocked(std::string_view rel_path) const {
        if (rel_path.empty()) {
            return VfsEntryType::Directory;
        }
        const std::string key{rel_path};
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
        for (const auto part : FS::SplitPathComponents(rel_path)) {
            if (part.empty() || part == ".") {
                continue;
            }
            if (!prefix.empty() && staged_files.contains(prefix)) {
                return VfsEntryType::None;
            }
            prefix = JoinRelPath(prefix, part);
        }
        return live_vfs.GetEntryType(JoinRelPath(live_dir_utf8, rel_path));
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
        bool ok = true;
        for (const auto& rel : rel_paths) {
            const auto target_utf8 = JoinRelPath(live_dir_utf8, rel);
            ok = live_vfs.CloseFilesUnderPath(target_utf8) && ok;
            if (backing_vfs != nullptr) {
                ok = backing_vfs->CloseFilesUnderPath(target_utf8) && ok;
            }
        }
        return ok;
    }

    bool MaterializeFileForWriteLocked(const std::string& rel_path, bool copy_existing) {
        if (prepared || recovery_failed) {
            return false;
        }
        if (staged_files.contains(rel_path)) {
            dirty = true;
            return true;
        }
        if (ResolveEntryTypeLocked(rel_path) != VfsEntryType::File) {
            return false;
        }
        if (!EnsureWorkDirAndParentsLocked(ExtractParentRel(rel_path))) {
            return false;
        }
        if (copy_existing) {
            const auto src = LiveTargetPath(rel_path);
            const auto dst = WorkTargetPath(rel_path);
            std::error_code ec;
            std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing,
                                       ec);
            if (ec) {
                LOG_ERROR(Service_FS, "Failed to materialize save file {} to {}: {}",
                          PathToForwardUTF8(src), PathToForwardUTF8(dst), ec.message());
                return false;
            }
        }
        staged_files.insert(rel_path);
        dirty = true;
        ++generation;
        return true;
    }

    bool DeleteDirRecursiveLocked(const std::string& rel_dir) {
        if (prepared || recovery_failed) {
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
        std::error_code ec;
        if (std::filesystem::exists(live_target, ec) &&
            std::filesystem::is_directory(live_target, ec)) {
            tombstones.insert(rel_dir);
            for (const auto& entry : std::filesystem::recursive_directory_iterator(live_target, ec)) {
                if (ec) {
                    break;
                }
                const auto rel_entry = PathToForwardUTF8(
                    std::filesystem::relative(entry.path(), live_dir, ec));
                if (!ec && !rel_entry.empty() && rel_entry != ".") {
                    tombstones.insert(rel_entry);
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
        if (prepared || recovery_failed) {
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
            std::filesystem::copy_file(LiveTargetPath(old_rel), WorkTargetPath(new_rel),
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
        if (prepared || recovery_failed) {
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
                std::filesystem::remove(path, cleanup_ec);
            }
            for (const auto& d : SortPathsDeepestFirst(created_disk_dirs)) {
                std::filesystem::remove(WorkTargetPath(d), cleanup_ec);
            }
        };

        // Build destination privately on disk without exposing partial changes in the overlay.
        for (const auto& d : dest_dir_set) {
            const auto disk_dir = WorkTargetPath(d);
            std::error_code dir_ec;
            const bool existed = std::filesystem::exists(disk_dir, dir_ec);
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
            std::filesystem::copy_file(src_path, dst_path,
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
            RecoverOnOpenLocked();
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
            const auto live_target = LiveTargetPath(f);
            if (std::filesystem::is_regular_file(live_target, ec)) {
                files_to_backup.push_back(f);
            } else {
                files_to_create.push_back(f);
                if (std::filesystem::is_directory(live_target, ec)) {
                    dirs_to_remove.push_back(f);
                }
            }
        }

        for (const auto& t : tombstones) {
            if (staged_files.contains(t) || created_dirs.contains(t)) {
                continue;
            }
            const auto live_target = LiveTargetPath(t);
            if (std::filesystem::is_regular_file(live_target, ec)) {
                files_to_backup.push_back(t);
                files_to_remove.push_back(t);
            } else if (std::filesystem::is_directory(live_target, ec)) {
                dirs_to_remove.push_back(t);
            }
        }

        for (const auto& d : created_dirs) {
            const auto live_target = LiveTargetPath(d);
            if (std::filesystem::is_regular_file(live_target, ec)) {
                files_to_backup.push_back(d);
                files_to_remove.push_back(d);
            }
        }

        std::sort(files_to_backup.begin(), files_to_backup.end());
        files_to_backup.erase(std::unique(files_to_backup.begin(), files_to_backup.end()),
                              files_to_backup.end());

        FS::RemoveDirRecursively(prev_dir);
        for (const auto& rel : files_to_backup) {
            const auto src = LiveTargetPath(rel);
            const auto dst = prev_dir / FS::ToU8String(rel);
            if (!FS::CreateParentDirs(dst)) {
                FS::RemoveDirRecursively(prev_dir);
                return ResultUnknown;
            }
            std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing,
                                       ec);
            if (ec) {
                FS::RemoveDirRecursively(prev_dir);
                return ResultUnknown;
            }
        }

        std::vector<std::string> dirs_to_create;
        for (const auto& d : dirs_to_create_set) {
            if (!std::filesystem::is_directory(LiveTargetPath(d), ec)) {
                dirs_to_create.push_back(d);
            }
        }

        // Write crash-recovery manifest atomically before mutating live_dir.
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
            {
                FS::IOFile marker{tmp_marker, FS::FileAccessMode::Write};
                const auto dumped =
                    manifest.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
                if (!marker.IsOpen() || marker.WriteString(dumped) != dumped.size() ||
                    !marker.Close()) {
                    std::filesystem::remove(tmp_marker, ec);
                    FS::RemoveDirRecursively(prev_dir);
                    return ResultUnknown;
                }
            }
            ec = live_vfs.ReplaceFileContents(tmp_marker, committing_marker);
            if (ec) {
                std::filesystem::remove(tmp_marker, ec);
                FS::RemoveDirRecursively(prev_dir);
                return ResultUnknown;
            }
        }

        std::vector<std::string> applied_prev_files;
        std::vector<std::string> applied_created_files;
        std::vector<std::string> applied_created_dirs;
        std::vector<std::string> applied_removed_dirs;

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
            if (!FS::RemoveFile(LiveTargetPath(rel), ec)) {
                rollback_partial();
                return ResultUnknown;
            }
            applied_prev_files.push_back(rel);
        }

        // 2. Remove dirs replaced by staged files (if any).
        for (const auto& d : SortPathsDeepestFirst(dirs_to_remove)) {
            const auto target = LiveTargetPath(d);
            if (std::filesystem::is_directory(target, ec)) {
                if (!std::filesystem::remove(target, ec)) {
                    rollback_partial();
                    return ResultUnknown;
                }
                applied_removed_dirs.push_back(d);
            }
        }

        // 3. Create new directories.
        for (const auto& d : dirs_to_create) {
            if (!FS::CreateDirs(LiveTargetPath(d))) {
                rollback_partial();
                return ResultUnknown;
            }
            applied_created_dirs.push_back(d);
        }

        // 4. Atomically publish each staged file via stage_tmp in journal_dir (same parent volume).
        const auto backup_set =
            std::set<std::string>(files_to_backup.begin(), files_to_backup.end());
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
            std::filesystem::copy_file(src, stage_tmp_file,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec) {
                rollback_partial();
                return ResultUnknown;
            }
            if (ShouldInjectFault(SaveJournalFaultPoint::PublishReplace, rel)) {
                std::filesystem::remove(stage_tmp_file, ec);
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
        return ResultSuccess;
    }

    Result FinalizeCommitLocked(u64 owner_id) {
        if (recovery_failed) {
            return ResultUnknown;
        }
        if (!prepared) {
            return ResultSuccess;
        }
        if (prepared_owner_id != owner_id || revert_pending) {
            return ResultTargetLocked;
        }
        std::error_code ec;
        std::filesystem::remove(stage_tmp_file, ec);
        if (ec) {
            return ResultUnknown;
        }
        if (ShouldInjectFault(SaveJournalFaultPoint::RemoveCommitMarker, {})) {
            return ResultUnknown;
        }
        const bool marker_exists = std::filesystem::exists(committing_marker, ec);
        if (ec) {
            return ResultUnknown;
        }
        if (marker_exists) {
            if (!std::filesystem::remove(committing_marker, ec) || ec) {
                LOG_ERROR(Service_FS, "Failed to remove save commit marker {}: {}",
                          PathToForwardUTF8(committing_marker), ec.message());
                return ResultUnknown;
            }
        }
        FS::RemoveDirRecursively(prev_dir);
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
        revert_pending = false;
        prepared_by_multi_commit = false;
        prepared_owner_id = 0;
        prepared_decision_file.clear();
        dirty = false;
        ++generation;
        CleanupEmptyJournalDir(journal_dir);
        return ResultSuccess;
    }

    bool RevertPreparedCommitLocked(u64 owner_id) {
        if (!prepared) {
            return true;
        }
        if (prepared_owner_id != owner_id) {
            return false;
        }
        revert_pending = true;
        std::set<std::string> affected_set;
        affected_set.insert(prepared_prev_files.begin(), prepared_prev_files.end());
        affected_set.insert(prepared_created_files.begin(), prepared_created_files.end());
        std::vector<std::string> affected_paths(affected_set.begin(), affected_set.end());
        CloseLiveHandlesForPathsLocked(affected_paths);

        if (!RestoreLiveFromBackupLocked(prepared_created_files, prepared_created_dirs,
                                         prepared_removed_dirs, prepared_prev_files, true)) {
            LOG_ERROR(Service_FS,
                      "Failed to revert prepared commit for {}; retaining journal",
                      live_dir_utf8);
            return false;
        }

        prepared_prev_files.clear();
        prepared_created_files.clear();
        prepared_created_dirs.clear();
        prepared_removed_dirs.clear();
        prepared = false;
        revert_pending = false;
        prepared_by_multi_commit = false;
        prepared_owner_id = 0;
        prepared_decision_file.clear();
        ++generation;
        CleanupEmptyJournalDir(journal_dir);
        return true;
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
    SaveTransactionMeta meta, OpenMode perms) {
    const auto canonical = NormalizeLiveDirPath(live_dir);
    const auto key = PathToForwardUTF8(canonical);

    std::shared_ptr<TransactionState> state;
    {
        std::scoped_lock lk{g_state_registry_mutex};
        std::erase_if(g_state_registry, [](const auto& kv) { return kv.second.expired(); });
        if (const auto it = g_state_registry.find(key); it != g_state_registry.end()) {
            state = it->second.lock();
        }
        if (!state) {
            state = std::make_shared<TransactionState>(canonical, backing_vfs, std::move(meta));
            g_state_registry[key] = state;
        } else {
            std::scoped_lock state_lk{state->mutex};
            if (backing_vfs != nullptr && state->backing_vfs == nullptr) {
                state->backing_vfs = backing_vfs;
            }
            if (state->meta.program_id == 0 && meta.program_id != 0) {
                state->meta = meta;
            }
            if (state->recovery_failed) {
                state->RecoverOnOpenLocked();
            }
        }
    }

    return std::make_shared<TransactionalSaveDirectory>(std::move(state), std::string{}, perms);
}

bool TransactionalSaveDirectory::RecoverPendingJournal(const std::filesystem::path& live_dir,
                                                       RealVfsFilesystem* backing_vfs) {
    const auto canonical = NormalizeLiveDirPath(live_dir);
    const auto key = PathToForwardUTF8(canonical);

    {
        std::scoped_lock lk{g_state_registry_mutex};
        std::erase_if(g_state_registry, [](const auto& kv) { return kv.second.expired(); });
        if (const auto it = g_state_registry.find(key); it != g_state_registry.end()) {
            if (auto existing = it->second.lock()) {
                std::scoped_lock state_lk{existing->mutex};
                if (existing->recovery_failed) {
                    existing->RecoverOnOpenLocked();
                }
                return !existing->recovery_failed;
            }
        }
    }

    const auto parent = canonical.parent_path();
    const auto leaf = FS::PathToUTF8String(canonical.filename());
    const auto journal_dir = parent / ".lichii_save_journal";
    std::error_code ec;
    const bool has_pending =
        std::filesystem::exists(journal_dir / FS::ToU8String(leaf + ".committing"), ec) ||
        std::filesystem::exists(journal_dir / FS::ToU8String(leaf + ".prev"), ec) ||
        std::filesystem::exists(journal_dir / FS::ToU8String(leaf + ".work"), ec) ||
        std::filesystem::exists(journal_dir / FS::ToU8String(leaf + ".stage_tmp"), ec);
    if (!has_pending) {
        return true;
    }

    TransactionState state{canonical, backing_vfs, {}};
    return !state.recovery_failed;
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
    if (state->prepared || state->recovery_failed) {
        return false;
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
    if (state->prepared || state->recovery_failed) {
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
    if (state->prepared || state->recovery_failed) {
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
    if (state->prepared || state->recovery_failed) {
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
    if (state->prepared || state->recovery_failed) {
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
    if (state->prepared || state->recovery_failed) {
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
    if (state->created_dirs.contains(rel_path)) {
        return JoinRelPath(state->work_dir_utf8, rel_path);
    }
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
        if (state->prepared) {
            return ResultTargetLocked;
        }
        const bool had_dirty = state->dirty;
        const u64 local_owner = AllocateCommitOwnerId();
        const Result prep = state->PrepareCommitLocked(local_owner, {});
        if (prep != ResultSuccess) {
            return prep;
        }
        if (had_dirty) {
            const Result fin = state->FinalizeCommitLocked(local_owner);
            if (fin != ResultSuccess) {
                return fin;
            }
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

Result TransactionalSaveDirectory::RollbackDirectory() {
    std::scoped_lock lk{state->mutex};
    if (state->prepared) {
        if (state->prepared_by_multi_commit ||
            !state->RevertPreparedCommitLocked(state->prepared_owner_id)) {
            return ResultTargetLocked;
        }
    }
    if (state->recovery_failed) {
        state->RecoverOnOpenLocked();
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
        const bool was_prepared = state->prepared;
        const Result res = state->FinalizeCommitLocked(owner_id);
        if (res != ResultSuccess) {
            return res;
        }
        if (was_prepared) {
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
    {
        FS::IOFile file{tmp_path, FS::FileAccessMode::Write};
        if (!file.IsOpen() || file.WriteString(dumped) != dumped.size() || !file.Close()) {
            std::filesystem::remove(tmp_path, ec);
            return ResultUnknown;
        }
    }
    ec = state->live_vfs.ReplaceFileContents(tmp_path, decision_path);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        return ResultUnknown;
    }
    return ResultSuccess;
}

void TransactionalSaveDirectory::ClearCommitDecision(u64 owner_id) {
    std::scoped_lock lk{state->mutex};
    const auto decision_path =
        state->journal_dir / FS::ToU8String(fmt::format("multi_{:016x}.committed", owner_id));
    std::error_code ec;
    std::filesystem::remove(decision_path, ec);
    CleanupEmptyJournalDir(state->journal_dir);
}

const std::filesystem::path& TransactionalSaveDirectory::GetLivePath() const {
    return state->live_dir;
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
