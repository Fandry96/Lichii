// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <set>
#include <unordered_map>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#endif
#include "common/assert.h"
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"

// For FileTimeStampRaw
#include <sys/stat.h>

#ifdef _WIN32
#include <cstdio> // _getmaxstdio
#else
#include <sys/resource.h> // getrlimit
#endif

#ifdef _MSC_VER
#define stat _stat64
#endif

#ifdef __ANDROID__
#include "common/fs/fs_android.h"
#endif

namespace FileSys {



namespace FS = Common::FS;

namespace {

// Files the cache keeps open. It has to stay below the process's open-file limit (the C runtime's
// on Windows, RLIMIT_NOFILE elsewhere) with room to spare: at the limit every other open fails
// (saves, shader caches, and the cache's own next file, which it only evicts for once it reaches
// its cap).
size_t MaxOpenFiles() {
#ifdef _WIN32
    static const size_t limit = static_cast<size_t>((std::max)(_getmaxstdio() - 512, 64));
#else
    static const size_t limit = [] {
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) {
            return size_t{8192};
        }
        return static_cast<size_t>(std::max<rlim_t>(rl.rlim_cur, 576) - 512);
    }();
#endif
    return (std::min)(size_t{8192}, limit);
}

bool IsWithinRoot(std::string_view root, std::string_view full_path) {
    if (root.empty())
        return true;

    if (full_path.size() < root.size() || full_path.substr(0, root.size()) != root)
        return false;

    return full_path.size() == root.size() || root.back() == '/' || root.back() == '\\' ||
           full_path[root.size()] == '/' || full_path[root.size()] == '\\';
}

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

std::filesystem::path WeaklyCanonicalLogical(const std::filesystem::path& path,
                                             std::error_code& ec) {
    ec.clear();
    const auto logical = StripExtendedPathPrefix(path);
    auto canonical = std::filesystem::weakly_canonical(FS::NativePath(logical), ec);
    if (ec || canonical.empty()) {
        return logical.lexically_normal();
    }
    return StripExtendedPathPrefix(canonical);
}

std::string FormatPathForComparison(const std::filesystem::path& path) {
#ifdef _WIN32
    auto wide = StripExtendedPathPrefix(path).native();
    if (!wide.empty()) {
        CharLowerBuffW(wide.data(), static_cast<DWORD>(wide.size()));
    }
    return FS::SanitizePath(FS::PathToUTF8String(std::filesystem::path{std::move(wide)}),
                            FS::DirectorySeparator::PlatformDefault);
#else
    return FS::SanitizePath(FS::PathToUTF8String(path), FS::DirectorySeparator::PlatformDefault);
#endif
}

std::string NormalizePathForComparison(std::string_view path) {
    const auto sanitized = FS::SanitizePath(path, FS::DirectorySeparator::PlatformDefault);
    if (sanitized.empty()) {
        return {};
    }
    std::error_code ec;
    const auto fs_path = std::filesystem::path{FS::ToU8String(sanitized)};
    return FormatPathForComparison(WeaklyCanonicalLogical(fs_path, ec));
}

std::string NormalizeEntryPathForComparison(std::string_view path) {
    const auto sanitized = FS::SanitizePath(path, FS::DirectorySeparator::PlatformDefault);
    if (sanitized.empty()) {
        return {};
    }
    std::error_code ec;
    const auto fs_path = FS::RemoveTrailingSeparators(
        StripExtendedPathPrefix(std::filesystem::path{FS::ToU8String(sanitized)})
            .lexically_normal());
    const auto leaf = fs_path.filename();
    std::filesystem::path chosen;
    if (leaf.empty() || leaf == "." || leaf == "..") {
        chosen = WeaklyCanonicalLogical(fs_path, ec);
    } else {
        const auto parent = fs_path.parent_path();
        if (parent.empty()) {
            auto canonical_cwd = WeaklyCanonicalLogical(std::filesystem::path{"."}, ec);
            chosen = (ec || canonical_cwd.empty()) ? leaf : (canonical_cwd / leaf);
        } else {
            auto canonical_parent = WeaklyCanonicalLogical(parent, ec);
            chosen = canonical_parent / leaf;
        }
    }
    return FormatPathForComparison(chosen);
}

std::string RemapRenamedPath(const std::string& existing_path, const std::string& old_root,
                             const std::string& new_root, const std::string& entry_old_root,
                             bool match_children) {
    if (match_children) {
        if (IsWithinRoot(old_root, existing_path)) {
            return new_root + existing_path.substr(old_root.size());
        }
        if (!entry_old_root.empty()) {
            std::filesystem::path cur = FS::RemoveTrailingSeparators(
                StripExtendedPathPrefix(std::filesystem::path{FS::ToU8String(existing_path)})
                    .lexically_normal());
            std::filesystem::path suffix;
            while (true) {
                const auto leaf = cur.filename();
                const auto parent = cur.parent_path();
                if (leaf.empty() || parent.empty() || parent == cur) {
                    break;
                }
                suffix = suffix.empty() ? leaf : (leaf / suffix);
                cur = FS::RemoveTrailingSeparators(parent);
                if (NormalizeEntryPathForComparison(FS::PathToUTF8String(cur)) == entry_old_root) {
                    return FS::SanitizePath(new_root + '/' + FS::PathToUTF8String(suffix),
                                            FS::DirectorySeparator::PlatformDefault);
                }
            }
        }
        return {};
    }
    if (existing_path == old_root) {
        return new_root;
    }
    if (!entry_old_root.empty() &&
        NormalizeEntryPathForComparison(existing_path) == entry_old_root) {
        return new_root;
    }
    return {};
}

constexpr FS::FileAccessMode ModeFlagsToFileAccessMode(OpenMode mode) {
    switch (mode) {
    case OpenMode::Read:
        return FS::FileAccessMode::Read;
    case OpenMode::Write:
    case OpenMode::ReadWrite:
    case OpenMode::AllowAppend:
    case OpenMode::All:
        return FS::FileAccessMode::ReadWrite;
    default:
        return {};
    }
}

} // Anonymous namespace

RealVfsFilesystem::RealVfsFilesystem() : RealVfsFilesystem(MaxOpenFiles()) {}

RealVfsFilesystem::RealVfsFilesystem(std::size_t max_open_files_)
    : VfsFilesystem(nullptr), state(std::make_shared<RealVfsSharedState>(max_open_files_)) {}

RealVfsFilesystem::~RealVfsFilesystem() {
    // Files outliving this object only touch the shared state block, which
    // stays valid until the last file referencing it is gone. Mark the
    // filesystem as gone so outstanding files stop mutating the reference
    // lists, cache and observers during teardown (see Lichii #1673).
    // Taken so a file operation that is mid-call into this object finishes
    // before teardown continues, and later ones see alive == false.
    std::scoped_lock lk{state->list_lock};
    state->alive.store(false);
}

std::string RealVfsFilesystem::GetName() const {
    return "Real";
}

bool RealVfsFilesystem::IsReadable() const {
    return true;
}

bool RealVfsFilesystem::IsWritable() const {
    return true;
}

VfsEntryType RealVfsFilesystem::GetEntryType(std::string_view path_) const {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    if (!FS::Exists(path)) {
        return VfsEntryType::None;
    }
    if (FS::IsDir(path)) {
        return VfsEntryType::Directory;
    }

    return VfsEntryType::File;
}

VirtualFile RealVfsFilesystem::OpenFileFromEntry(std::string_view path_, std::optional<u64> size,
                                                 OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    std::scoped_lock lk{state->list_lock};
    return OpenFileLocked(path, size, perms);
}

VirtualFile RealVfsFilesystem::OpenFileLocked(const std::string& path, std::optional<u64> size,
                                              OpenMode perms) {
    if (auto it = state->cache.find(path); it != state->cache.end()) {
        if (auto file = it->second.file.lock(); file) {
            return file;
        }
        CloseReferenceLocked(*state, *it->second.reference);
        DetachReferenceLocked(*state, it);
    }

    if (!size && !FS::IsFile(path)) {
        return nullptr;
    }

    auto reference = std::make_unique<FileReference>();
    reference->path = path;
    reference->size = size;
    auto file = std::make_shared<RealVfsFile>(*this, state, std::move(reference), perms);
    file->reference->self_file = file;
    InsertReferenceIntoListLocked(*state, *file->reference);
    state->cache[path] = {file, file->reference.get()};

    return file;
}

VirtualFile RealVfsFilesystem::OpenFile(std::string_view path_, OpenMode perms) {
    return OpenFileFromEntry(path_, {}, perms);
}

VirtualFile RealVfsFilesystem::CreateFile(std::string_view path_, OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    std::unique_lock lk{state->list_lock};
#ifdef _WIN32
    CloseCachedReferenceLocked(*state, lk, path);
#endif
    const auto entry = state->cache.find(path);

    // Current usages of CreateFile expect to delete the contents of an existing file.
    if (FS::IsFile(path)) {
        FS::IOFile temp{path, FS::FileAccessMode::Write, FS::FileType::BinaryFile};

        if (!temp.IsOpen()) {
            return nullptr;
        }
    } else if (!FS::NewFile(path)) {
        return nullptr;
    }

    if (entry != state->cache.end()) {
        entry->second.reference->size.reset();
        DetachReferenceLocked(*state, entry);
    }
    return OpenFileLocked(path, {}, perms);
}

VirtualFile RealVfsFilesystem::CopyFile(std::string_view old_path_, std::string_view new_path_) {
    // Unused
    return nullptr;
}

VirtualFile RealVfsFilesystem::MoveFile(std::string_view old_path_, std::string_view new_path_) {
    const auto old_path = FS::SanitizePath(old_path_, FS::DirectorySeparator::PlatformDefault);
    const auto new_path = FS::SanitizePath(new_path_, FS::DirectorySeparator::PlatformDefault);
    std::unique_lock lk{state->list_lock};
    if (!RenameFileLocked(*state, lk, old_path, new_path)) {
        return nullptr;
    }
    return OpenFileLocked(new_path, {}, OpenMode::ReadWrite);
}

std::error_code RealVfsFilesystem::ReplaceFileContents(const std::filesystem::path& staging,
                                                       const std::filesystem::path& destination) {
    const auto logical_destination = StripExtendedPathPrefix(destination);
    const auto path = FS::SanitizePath(FS::PathToUTF8String(logical_destination),
                                       FS::DirectorySeparator::PlatformDefault);
    std::unique_lock lk{state->list_lock};
    CloseFilesUnderPathLocked(*state, lk, path);

    std::error_code ec;
#ifdef _WIN32
    if (!MoveFileExW(FS::NativePath(staging).c_str(), FS::NativePath(destination).c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ec = std::error_code{static_cast<int>(GetLastError()), std::system_category()};
    }
#else
    std::filesystem::rename(staging, destination, ec);
#endif
    if (!ec) {
        const auto canonical_dest = NormalizePathForComparison(path);
        const auto invalidate_sizes = [&](RealVfsSharedState::ReferenceListType& refs) {
            for (auto& ref : refs) {
                if (ref.detached) {
                    continue;
                }
                if (ref.path == path ||
                    (!canonical_dest.empty() &&
                     NormalizePathForComparison(ref.path) == canonical_dest)) {
                    ref.size.reset();
                }
            }
        };
        invalidate_sizes(state->open_references);
        invalidate_sizes(state->closed_references);
    }
    return ec;
}

bool RealVfsFilesystem::CloseFilesUnderPath(std::string_view dir_path) {
    std::unique_lock lk{state->list_lock};
    return CloseFilesUnderPathLocked(*state, lk, dir_path);
}

bool RealVfsFilesystem::CloseFilesUnderPaths(const std::vector<std::string>& dir_paths) {
    std::vector<std::string_view> views;
    views.reserve(dir_paths.size());
    for (const auto& path : dir_paths) {
        views.push_back(path);
    }
    std::unique_lock lk{state->list_lock};
    return CloseFilesUnderPathsLocked(*state, lk, views);
}

bool RealVfsFilesystem::FlushFilesUnderPath(std::string_view dir_path) {
    const auto sanitized_root =
        FS::SanitizePath(dir_path, FS::DirectorySeparator::PlatformDefault);
    if (sanitized_root.empty()) {
        return true;
    }
    const auto canonical_root = NormalizePathForComparison(sanitized_root);
    const auto matches_root = [&](const FileReference& ref) {
        if (IsWithinRoot(sanitized_root, ref.path)) {
            return true;
        }
        if (canonical_root.empty()) {
            return false;
        }
        const auto canonical_candidate = NormalizePathForComparison(ref.path);
        return !canonical_candidate.empty() && IsWithinRoot(canonical_root, canonical_candidate);
    };

    std::scoped_lock lk{state->list_lock};
    bool ok = true;
    for (auto& ref : state->open_references) {
        if (!matches_root(ref)) {
            continue;
        }
        if (!ref.detached && ref.pending_close_error) {
            ok = false;
        }
        if (ref.file && ref.file->GetAccessMode() != FS::FileAccessMode::Read &&
            (ref.wrote || ref.file->HasError())) {
            const bool had_error = ref.file->HasError();
            if (!ref.file->Flush() || ref.file->HasError() || had_error) {
                ok = false;
                NotifyWritebackObserversLocked(*state, ref);
            }
        }
    }
    for (const auto& closed_ref : state->closed_references) {
        if (!closed_ref.detached && closed_ref.pending_close_error && matches_root(closed_ref)) {
            ok = false;
            break;
        }
    }
    return ok;
}

void RealVfsFilesystem::RegisterWritebackObserver(std::string_view dir_path,
                                                  std::shared_ptr<std::atomic_bool> failed) {
    if (!failed) {
        return;
    }
    const auto sanitized = FS::SanitizePath(dir_path, FS::DirectorySeparator::PlatformDefault);
    std::scoped_lock lk{state->list_lock};
    std::erase_if(state->writeback_observers,
                  [](const auto& observer) { return observer.failed.expired(); });
    state->writeback_observers.push_back({sanitized, std::move(failed)});
}

std::vector<RealVfsFilesystem::PendingRekey> RealVfsFilesystem::CollectRenamedReferencesLocked(
    RealVfsSharedState& state, const std::string& old_path, const std::string& new_path,
    bool match_children) {
    const auto entry_old = NormalizeEntryPathForComparison(old_path);
    std::vector<PendingRekey> refs_to_rekey;
    const auto collect_refs = [&](RealVfsSharedState::ReferenceListType& refs) {
        for (auto& ref : refs) {
            if (ref.detached) {
                continue;
            }
            auto remapped =
                RemapRenamedPath(ref.path, old_path, new_path, entry_old, match_children);
            if (!remapped.empty()) {
                refs_to_rekey.push_back({&ref, ref.path, std::move(remapped)});
            }
        }
    };
    collect_refs(state.open_references);
    collect_refs(state.closed_references);
    return refs_to_rekey;
}

void RealVfsFilesystem::ApplyRenamedReferencesLocked(
    RealVfsSharedState& state, const std::vector<PendingRekey>& refs_to_rekey) {
    std::set<FileReference*> rekeyed_refs;
    for (const auto& entry : refs_to_rekey) {
        entry.reference->path = entry.new_key;
        rekeyed_refs.insert(entry.reference);
    }
    for (const auto& entry : refs_to_rekey) {
        const auto src_it = state.cache.find(entry.old_key);
        if (src_it != state.cache.end() && src_it->second.reference == entry.reference) {
            if (src_it->first == entry.new_key) {
                continue;
            }
            if (auto dst_it = state.cache.find(entry.new_key); dst_it != state.cache.end()) {
                if (rekeyed_refs.contains(dst_it->second.reference)) {
                    state.cache.erase(src_it);
                    continue;
                }
                DetachReferenceLocked(state, dst_it);
            }
            auto node = state.cache.extract(src_it);
            node.key() = entry.new_key;
            state.cache.insert(std::move(node));
        } else {
            if (auto dst_it = state.cache.find(entry.new_key); dst_it != state.cache.end()) {
                if (!rekeyed_refs.contains(dst_it->second.reference)) {
                    DetachReferenceLocked(state, dst_it);
                    state.cache[entry.new_key] = {entry.reference->self_file, entry.reference};
                }
            } else {
                state.cache[entry.new_key] = {entry.reference->self_file, entry.reference};
            }
        }
    }
}

bool RealVfsFilesystem::RenameDirectory(std::string_view old_path_, std::string_view new_path_) {
    const auto old_path = FS::SanitizePath(old_path_, FS::DirectorySeparator::PlatformDefault);
    const auto new_path = FS::SanitizePath(new_path_, FS::DirectorySeparator::PlatformDefault);
    if (old_path.empty() || new_path.empty() || old_path == new_path) {
        return false;
    }
    std::unique_lock lk{state->list_lock};
    if (!CloseFilesUnderPathLocked(*state, lk, old_path)) {
        return false;
    }

    const auto refs_to_rekey = CollectRenamedReferencesLocked(*state, old_path, new_path, true);

    if (!FS::RenameDir(old_path, new_path)) {
        return false;
    }

    ApplyRenamedReferencesLocked(*state, refs_to_rekey);
    return true;
}

bool RealVfsFilesystem::CloseFilesUnderPathLocked(RealVfsSharedState& state,
                                                  std::unique_lock<std::mutex>& lk,
                                                  std::string_view dir_path) {
    const std::vector<std::string_view> single{dir_path};
    return CloseFilesUnderPathsLocked(state, lk, single);
}

bool RealVfsFilesystem::CloseFilesUnderPathsLocked(RealVfsSharedState& state,
                                                   std::unique_lock<std::mutex>& lk,
                                                   const std::vector<std::string_view>& dir_paths) {
    struct RootEntry {
        std::string sanitized_root;
        std::string canonical;
    };
    std::vector<RootEntry> roots;
    roots.reserve(dir_paths.size());
    for (const auto dir_path : dir_paths) {
        auto sanitized_root = FS::SanitizePath(dir_path, FS::DirectorySeparator::PlatformDefault);
        if (!sanitized_root.empty()) {
            auto canonical = NormalizePathForComparison(sanitized_root);
            roots.push_back({std::move(sanitized_root), std::move(canonical)});
        }
    }
    if (roots.empty()) {
        return true;
    }

    struct CheckedRef {
        std::string path;
        bool matched{};
    };
    std::unordered_map<const FileReference*, CheckedRef> checked_refs;

    const auto matches_any_root = [&](const FileReference& ref) {
        if (const auto it = checked_refs.find(&ref);
            it != checked_refs.end() && it->second.path == ref.path) {
            return it->second.matched;
        }
        bool matched = false;
        for (const auto& r : roots) {
            if (IsWithinRoot(r.sanitized_root, ref.path)) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            const auto canonical_candidate = NormalizePathForComparison(ref.path);
            if (!canonical_candidate.empty()) {
                for (const auto& r : roots) {
                    if (!r.canonical.empty() && IsWithinRoot(r.canonical, canonical_candidate)) {
                        matched = true;
                        break;
                    }
                }
            }
        }
        checked_refs.insert_or_assign(&ref, CheckedRef{ref.path, matched});
        return matched;
    };

    bool ok = true;
    auto it = state.open_references.begin();
    while (it != state.open_references.end()) {
        FileReference& target = *it;
        if (!matches_any_root(target)) {
            ++it;
            continue;
        }
        if (target.active_reads > 0) {
            if (auto keep_alive = target.self_file.lock()) {
                target.pending_closes++;
                state.reads_cv.wait(lk, [&] { return target.active_reads == 0; });
                if (--target.pending_closes == 0) {
                    state.reads_cv.notify_all();
                }
                if (target.file) {
                    CloseReferenceLocked(state, target);
                }
                if (target.pending_close_error) {
                    ok = false;
                }
                lk.unlock();
                keep_alive.reset();
                lk.lock();
                it = state.open_references.begin();
                continue;
            }
        }
        ++it;
        CloseReferenceLocked(state, target);
        if (target.pending_close_error) {
            ok = false;
        }
    }
    for (const auto& closed_ref : state.closed_references) {
        if (!closed_ref.detached && closed_ref.pending_close_error &&
            matches_any_root(closed_ref)) {
            ok = false;
            break;
        }
    }
    return ok;
}

bool RealVfsFilesystem::RenameFileLocked(RealVfsSharedState& state,
                                         std::unique_lock<std::mutex>& lk,
                                         const std::string& old_path, const std::string& new_path) {
    if (old_path.empty() || new_path.empty() || old_path == new_path) {
        return false;
    }
    if (!CloseFilesUnderPathLocked(state, lk, old_path)) {
        return false;
    }

    const auto refs_to_rekey = CollectRenamedReferencesLocked(state, old_path, new_path, false);

    if (!FS::RenameFile(old_path, new_path)) {
        return false;
    }

    ApplyRenamedReferencesLocked(state, refs_to_rekey);
    if (refs_to_rekey.empty()) {
        if (auto destination = state.cache.find(new_path); destination != state.cache.end()) {
            DetachReferenceLocked(state, destination);
        }
    }
    return true;
}

bool RealVfsFilesystem::DeleteFile(std::string_view path_) {
    return DeleteFileWithResult(path_).IsSuccess();
}

Result RealVfsFilesystem::DeleteFileWithResult(std::string_view path_) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    std::unique_lock lk{state->list_lock};
#ifdef _WIN32
    CloseCachedReferenceLocked(*state, lk, path);
#endif
    const auto entry = state->cache.find(path);
    std::error_code ec;
    if (!FS::RemoveFile(std::filesystem::path{FS::ToU8String(path)}, ec)) {
#ifdef _WIN32
        if (ec == std::error_code{ERROR_SHARING_VIOLATION, std::system_category()} ||
            ec == std::error_code{ERROR_LOCK_VIOLATION, std::system_category()}) {
            return ResultTargetLocked;
        }
#endif
        if (ec == std::errc::permission_denied || ec == std::errc::read_only_file_system) {
            return ResultPermissionDenied;
        }
        if (ec == std::errc::invalid_argument || ec == std::errc::is_a_directory) {
            return ResultInvalidPath;
        }
        return ResultUnknown;
    }
    if (entry != state->cache.end()) {
        DetachReferenceLocked(*state, entry);
    }
    return ResultSuccess;
}

VirtualDir RealVfsFilesystem::OpenDirectory(std::string_view path_, OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    return std::make_shared<RealVfsDirectory>(*this, path, perms);
}

VirtualDir RealVfsFilesystem::CreateDirectory(std::string_view path_, OpenMode perms) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    if (!FS::CreateDirs(path)) {
        return nullptr;
    }
    return std::make_shared<RealVfsDirectory>(*this, path, perms);
}

VirtualDir RealVfsFilesystem::CopyDirectory(std::string_view old_path_,
                                            std::string_view new_path_) {
    // Unused
    return nullptr;
}

VirtualDir RealVfsFilesystem::MoveDirectory(std::string_view old_path_,
                                            std::string_view new_path_) {
    if (!RenameDirectory(old_path_, new_path_)) {
        return nullptr;
    }
    return OpenDirectory(new_path_, OpenMode::ReadWrite);
}

bool RealVfsFilesystem::DeleteDirectory(std::string_view path_) {
    const auto path = FS::SanitizePath(path_, FS::DirectorySeparator::PlatformDefault);
    return FS::RemoveDirRecursively(path);
}

void RealVfsFilesystem::RefreshReferenceLocked(RealVfsSharedState& state, FileReference& reference,
                                               OpenMode perms) {
    // The owning filesystem is gone: leave the reference lists untouched. The
    // caller still owns `reference` and may keep using an already-open handle,
    // but nothing is reopened or re-linked after teardown.
    if (!state.alive.load()) {
        return;
    }

    // Temporarily remove from list.
    RemoveReferenceFromListLocked(state, reference);

    // Restore file if needed.
    if (!reference.file && !reference.detached) {
        EvictSingleReferenceLocked(state);

        reference.file = FS::FileOpen(reference.path, ModeFlagsToFileAccessMode(perms),
                                      FS::FileType::BinaryFile);
        if (reference.file) {
            state.num_open_files++;
        }
    }

    // Reinsert into list.
    InsertReferenceIntoListLocked(state, reference);
}

void RealVfsFilesystem::DropReference(RealVfsSharedState& state, FileReference& reference) {
    // Safe to run after the owning filesystem is gone: everything this touches
    // lives in the shared block, which outlives every file using it.
    std::scoped_lock lk{state.list_lock};

    // Remove from list.
    RemoveReferenceFromListLocked(state, reference);
    if (const auto it = state.cache.find(reference.path);
        it != state.cache.end() && it->second.reference == &reference) {
        state.cache.erase(it);
    }

    // Close the file.
    if (reference.file) {
        CloseFileLocked(state, reference);
    }
}

void RealVfsFilesystem::DetachReferenceLocked(RealVfsSharedState& state,
                                              RealVfsSharedState::FileCache::iterator entry) {
    entry->second.reference->detached = true;
    state.cache.erase(entry);
}

void RealVfsFilesystem::CloseCachedReferenceLocked(RealVfsSharedState& state,
                                                   std::unique_lock<std::mutex>& lk,
                                                   const std::string& path) {
    while (true) {
        const auto it = state.cache.find(path);
        if (it == state.cache.end()) {
            return;
        }
        FileReference* const ref = it->second.reference;
        if (!ref->file) {
            return;
        }
        if (ref->active_reads == 0) {
            CloseReferenceLocked(state, *ref);
            return;
        }
        auto keep_alive = it->second.file.lock();
        if (!keep_alive) {
            CloseReferenceLocked(state, *ref);
            return;
        }
        ref->pending_closes++;
        state.reads_cv.wait(lk, [&] { return ref->active_reads == 0; });
        if (--ref->pending_closes == 0) {
            state.reads_cv.notify_all();
        }
        if (ref->file) {
            CloseReferenceLocked(state, *ref);
        }
        lk.unlock();
        keep_alive.reset();
        lk.lock();
    }
}

void RealVfsFilesystem::CloseReferenceLocked(RealVfsSharedState& state, FileReference& reference) {
    if (!reference.file) {
        return;
    }
    RemoveReferenceFromListLocked(state, reference);
    CloseFileLocked(state, reference);
    InsertReferenceIntoListLocked(state, reference);
}

void RealVfsFilesystem::CloseFileLocked(RealVfsSharedState& state, FileReference& reference) {
    if (reference.wrote) {
        const bool had_error = reference.file->HasError();
        if (!reference.file->Close() || had_error) {
            reference.pending_close_error = true;
            NotifyWritebackObserversLocked(state, reference);
        }
    }
    reference.file.reset();
    reference.wrote = false;
    state.num_open_files--;
}

void RealVfsFilesystem::NotifyWritebackObserversLocked(RealVfsSharedState& state,
                                                       const FileReference& reference) {
    for (const auto& observer : state.writeback_observers) {
        if (IsWithinRoot(observer.path, reference.path) ||
            IsWithinRoot(NormalizePathForComparison(observer.path),
                         NormalizePathForComparison(reference.path))) {
            if (const auto failed = observer.failed.lock()) {
                failed->store(true);
            }
        }
    }
}

void RealVfsFilesystem::EvictSingleReferenceLocked(RealVfsSharedState& state) {
    if (state.num_open_files < state.max_open_files || state.open_references.empty()) {
        return;
    }

    for (auto it = state.open_references.rbegin(); it != state.open_references.rend(); ++it) {
        if (it->active_reads == 0 && it->pending_closes == 0) {
            CloseReferenceLocked(state, *it);
            return;
        }
    }
}

void RealVfsFilesystem::InsertReferenceIntoListLocked(RealVfsSharedState& state,
                                                      FileReference& reference) {
    if (reference.file) {
        state.open_references.push_front(reference);
    } else {
        state.closed_references.push_front(reference);
    }
}

void RealVfsFilesystem::RemoveReferenceFromListLocked(RealVfsSharedState& state,
                                                      FileReference& reference) {
    if (reference.file) {
        state.open_references.erase(state.open_references.iterator_to(reference));
    } else {
        state.closed_references.erase(state.closed_references.iterator_to(reference));
    }
}

RealVfsFile::RealVfsFile(RealVfsFilesystem& base_, std::shared_ptr<RealVfsSharedState> state_,
                         std::unique_ptr<FileReference> reference_, OpenMode perms_)
    : base(base_), state(std::move(state_)), reference(std::move(reference_)), perms(perms_) {}

RealVfsFile::~RealVfsFile() {
    RealVfsFilesystem::DropReference(*state, *reference);
}

std::string RealVfsFile::GetName() const {
    std::scoped_lock lk{state->list_lock};
    const auto& path = reference->path;
#ifdef __ANDROID__
    if (path[0] != '/') {
        return FS::Android::GetFilename(path);
    }
#endif
    // The last path component.
    const auto end = path.find_last_not_of("\\/");
    if (end == std::string::npos) {
        return "";
    }
    const auto separator = path.find_last_of("\\/", end);
    const auto begin = separator == std::string::npos ? 0 : separator + 1;
    return path.substr(begin, end + 1 - begin);
}

std::size_t RealVfsFile::GetSize() const {
    std::scoped_lock lk{state->list_lock};
    if (reference->size && !reference->detached) {
        return *reference->size;
    }
    RealVfsFilesystem::RefreshReferenceLocked(*state, *reference, perms);
    return reference->file ? reference->file->GetSize() : 0;
}

bool RealVfsFile::Resize(std::size_t new_size) {
    std::scoped_lock lk{state->list_lock};
    reference->size.reset();
    RealVfsFilesystem::RefreshReferenceLocked(*state, *reference, perms);
    return reference->file ? reference->file->SetSize(new_size) : false;
}

VirtualDir RealVfsFile::GetContainingDirectory() const {
    // The lock stays held across OpenDirectory: the filesystem destructor takes
    // it before marking the state dead, so the owner cannot go away mid-call.
    // OpenDirectory does not take list_lock itself.
    std::scoped_lock lk{state->list_lock};
    // The owning filesystem is gone: there is nothing left to open the
    // directory with.
    if (!state->alive.load()) {
        return nullptr;
    }
    return base.OpenDirectory(FS::GetParentPath(reference->path), perms);
}

bool RealVfsFile::IsWritable() const {
    return True(perms & OpenMode::Write);
}

bool RealVfsFile::IsReadable() const {
    return True(perms & OpenMode::Read);
}

std::size_t RealVfsFile::Read(u8* data, std::size_t length, std::size_t offset) const {
    if (!IsWritable()) {
        std::shared_ptr<FS::IOFile> io_file;
        {
            std::unique_lock lk{state->list_lock};
            state->reads_cv.wait(lk, [&] { return reference->pending_closes == 0; });
            RealVfsFilesystem::RefreshReferenceLocked(*state, *reference, perms);
            io_file = reference->file;
            if (io_file) {
                reference->active_reads++;
            }
        }
        if (!io_file) {
            return 0;
        }
        const std::size_t read = io_file->ReadAt(static_cast<u64>(offset), std::span{data, length});
        io_file.reset();
        {
            std::scoped_lock lk{state->list_lock};
            if (--reference->active_reads == 0 && reference->pending_closes > 0) {
                state->reads_cv.notify_all();
            }
        }
        return read;
    }
    std::scoped_lock lk{state->list_lock};
    RealVfsFilesystem::RefreshReferenceLocked(*state, *reference, perms);
    if (!reference->file || !reference->file->Seek(static_cast<s64>(offset))) {
        return 0;
    }
    return reference->file->ReadSpan(std::span{data, length});
}

std::size_t RealVfsFile::Write(const u8* data, std::size_t length, std::size_t offset) {
    std::scoped_lock lk{state->list_lock};
    reference->size.reset();
    RealVfsFilesystem::RefreshReferenceLocked(*state, *reference, perms);
    if (!reference->file || !reference->file->Seek(static_cast<s64>(offset))) {
        return 0;
    }
    const auto written = reference->file->WriteSpan(std::span{data, length});
    reference->wrote |= written != 0;
    return written;
}

bool RealVfsFile::Flush() {
    if (!IsWritable()) {
        return true;
    }
    std::scoped_lock lk{state->list_lock};
    const bool close_failed = std::exchange(reference->pending_close_error, false);
    const bool flushed = !reference->file || (reference->file->Flush() && !reference->file->HasError());
    return flushed && !close_failed;
}

bool RealVfsFile::Rename(std::string_view name) {
    std::unique_lock lk{state->list_lock};
    // The owning filesystem is gone: the cache this would re-key is no longer
    // being maintained.
    if (!state->alive.load()) {
        return false;
    }
    if (reference->detached) {
        return false;
    }
    const std::string path = reference->path;
    const auto new_path = FS::SanitizePath(FS::GetParentPath(path) + '/' + std::string(name),
                                           FS::DirectorySeparator::PlatformDefault);
    if (!RealVfsFilesystem::RenameFileLocked(*state, lk, path, new_path)) {
        return false;
    }
    reference->path = new_path;
    return true;
}

// TODO(DarkLordZach): MSVC would not let me combine the following two functions using 'if
// constexpr' because there is a compile error in the branch not used.

template <>
std::vector<VirtualFile> RealVfsDirectory::IterateEntries<RealVfsFile, VfsFile>() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }

    std::vector<VirtualFile> out;

    const FS::DirEntryCallable callback = [this,
                                           &out](const std::filesystem::directory_entry& entry) {
        const auto full_path_string = path + "/" + FS::PathToUTF8String(entry.path().filename());
        std::error_code size_ec;
        const u64 entry_size = entry.file_size(size_ec);
        out.emplace_back(base.OpenFileFromEntry(
            full_path_string, size_ec ? std::nullopt : std::optional<u64>{entry_size}, perms));

        return true;
    };

    FS::IterateDirEntries(path, callback, FS::DirEntryFilter::File);

    return out;
}

template <>
std::vector<VirtualDir> RealVfsDirectory::IterateEntries<RealVfsDirectory, VfsDirectory>() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }

    std::vector<VirtualDir> out;

    const FS::DirEntryCallable callback = [this,
                                           &out](const std::filesystem::directory_entry& entry) {
        const auto full_path_string = path + "/" + FS::PathToUTF8String(entry.path().filename());

        out.emplace_back(base.OpenDirectory(full_path_string, perms));

        return true;
    };

    FS::IterateDirEntries(path, callback, FS::DirEntryFilter::Directory);

    return out;
}

RealVfsDirectory::RealVfsDirectory(RealVfsFilesystem& base_, const std::string& path_,
                                   OpenMode perms_)
    : base(base_), path(FS::RemoveTrailingSlash(path_)), parent_path(FS::GetParentPath(path)),
      path_components(FS::SplitPathComponentsCopy(path)), perms(perms_) {
    if (!FS::Exists(path) && True(perms & OpenMode::Write)) {
        void(FS::CreateDirs(path));
    }
}

RealVfsDirectory::~RealVfsDirectory() = default;

std::shared_ptr<const std::atomic_bool> RealVfsDirectory::WatchWritebackErrors() {
    auto failed = std::make_shared<std::atomic_bool>(false);
    std::scoped_lock lk{base.state->list_lock};
    std::erase_if(base.state->writeback_observers,
                  [](const auto& observer) { return observer.failed.expired(); });
    base.state->writeback_observers.push_back({path, failed});
    return failed;
}

VirtualFile RealVfsDirectory::GetFileRelative(std::string_view relative_path) const {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    if (!FS::Exists(full_path) || FS::IsDir(full_path)
        || !IsWithinRoot(FS::SanitizePath(path), full_path)) {
        return nullptr;
    }
    return base.OpenFile(full_path, perms);
}

VirtualDir RealVfsDirectory::GetDirectoryRelative(std::string_view relative_path) const {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    if (!FS::Exists(full_path) || !FS::IsDir(full_path)
        || !IsWithinRoot(FS::SanitizePath(path), full_path)) {
        return nullptr;
    }
    return base.OpenDirectory(full_path, perms);
}

VirtualFile RealVfsDirectory::GetFile(std::string_view name) const {
    return GetFileRelative(name);
}

VirtualDir RealVfsDirectory::GetSubdirectory(std::string_view name) const {
    return GetDirectoryRelative(name);
}

VirtualFile RealVfsDirectory::CreateFileRelative(std::string_view relative_path) {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    if (!FS::CreateParentDirs(full_path) || !IsWithinRoot(FS::SanitizePath(path), full_path)) {
        return nullptr;
    }
    return base.CreateFile(full_path, perms);
}

VirtualDir RealVfsDirectory::CreateDirectoryRelative(std::string_view relative_path) {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(relative_path));
    return base.CreateDirectory(full_path, perms);
}

bool RealVfsDirectory::DeleteSubdirectoryRecursive(std::string_view name) {
    const auto full_path = FS::SanitizePath(this->path + '/' + std::string(name));
    return FS::RemoveDirRecursively(full_path);
}

std::vector<VirtualFile> RealVfsDirectory::GetFiles() const {
    return IterateEntries<RealVfsFile, VfsFile>();
}

FileTimeStampRaw RealVfsDirectory::GetFileTimeStamp(std::string_view path_) const {
    const auto full_path = FS::SanitizePath(path + '/' + std::string(path_));
    const auto fs_path = std::filesystem::path{FS::ToU8String(full_path)};

#ifdef _WIN32
    struct _stat64 file_status;
    const auto stat_result = _wstat64(FS::NativePath(fs_path).c_str(), &file_status);
#else
    struct stat file_status;
    const auto stat_result = stat(fs_path.c_str(), &file_status);
#endif

    if (stat_result != 0) {
        return {};
    }

    return {
        .created{static_cast<u64>(file_status.st_ctime)},
        .accessed{static_cast<u64>(file_status.st_atime)},
        .modified{static_cast<u64>(file_status.st_mtime)},
    };
}

std::vector<VirtualDir> RealVfsDirectory::GetSubdirectories() const {
    return IterateEntries<RealVfsDirectory, VfsDirectory>();
}

bool RealVfsDirectory::IsWritable() const {
    return True(perms & OpenMode::Write);
}

bool RealVfsDirectory::IsReadable() const {
    return True(perms & OpenMode::Read);
}

std::string RealVfsDirectory::GetName() const {
    return path_components.empty() ? "" : std::string(path_components.back());
}

VirtualDir RealVfsDirectory::GetParentDirectory() const {
    if (path_components.size() <= 1) {
        return nullptr;
    }

    return base.OpenDirectory(parent_path, perms);
}

VirtualDir RealVfsDirectory::CreateSubdirectory(std::string_view name) {
    // A name read from a game's files can hold "..", which must not lead out of this directory.
    const auto subdir_path = FS::SanitizePath((path + '/').append(name));
    if (!IsWithinRoot(FS::SanitizePath(path), subdir_path)) {
        return nullptr;
    }
    return base.CreateDirectory(subdir_path, perms);
}

VirtualFile RealVfsDirectory::CreateFile(std::string_view name) {
    const auto file_path = FS::SanitizePath((path + '/').append(name));
    if (!IsWithinRoot(FS::SanitizePath(path), file_path)) {
        return nullptr;
    }
    return base.CreateFile(file_path, perms);
}

bool RealVfsDirectory::DeleteSubdirectory(std::string_view name) {
    const std::string subdir_path = (path + '/').append(name);
    return FS::RemoveDir(subdir_path);
}

bool RealVfsDirectory::DeleteFile(std::string_view name) {
    return DeleteFileWithResult(name).IsSuccess();
}

Result RealVfsDirectory::DeleteFileWithResult(std::string_view name) {
    const std::string file_path = (path + '/').append(name);
    return base.DeleteFileWithResult(file_path);
}

bool RealVfsDirectory::Rename(std::string_view name) {
    const std::string new_name = (parent_path + '/').append(name);
    return base.MoveDirectory(path, new_name) != nullptr;
}

bool RealVfsDirectory::RenameSubdirectory(std::string_view src_path, std::string_view dest_path) {
    const auto sanitized_root = FS::SanitizePath(path, FS::DirectorySeparator::PlatformDefault);
    const auto full_src = FS::SanitizePath(path + '/' + std::string(src_path),
                                           FS::DirectorySeparator::PlatformDefault);
    const auto full_dest = FS::SanitizePath(path + '/' + std::string(dest_path),
                                            FS::DirectorySeparator::PlatformDefault);
    if (!IsWithinRoot(sanitized_root, full_src) || !IsWithinRoot(sanitized_root, full_dest)) {
        return false;
    }
    return base.RenameDirectory(full_src, full_dest);
}

Result RealVfsDirectory::CommitDirectory() {
    return base.FlushFilesUnderPath(path) ? ResultSuccess : ResultUnknown;
}

std::string RealVfsDirectory::GetFullPath() const {
    auto out = path;
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

std::filesystem::path RealVfsDirectory::GetLivePath() const {
    return std::filesystem::path{FS::ToU8String(path)};
}

std::map<std::string, VfsEntryType, std::less<>> RealVfsDirectory::GetEntries() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }

    std::map<std::string, VfsEntryType, std::less<>> out;

    const FS::DirEntryCallable callback = [&out](const std::filesystem::directory_entry& entry) {
        std::error_code dir_ec;
        const bool is_dir = entry.is_directory(dir_ec);
        if (dir_ec) {
            return true;
        }
        const auto filename = FS::PathToUTF8String(entry.path().filename());
        out.insert_or_assign(filename, is_dir ? VfsEntryType::Directory : VfsEntryType::File);
        return true;
    };

    FS::IterateDirEntries(path, callback);

    return out;
}

} // namespace FileSys
