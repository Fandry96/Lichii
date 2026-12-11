// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <mutex>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <utility>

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

std::mutex g_pre_commit_mutex;
PreCommitCallback g_pre_commit_callback;

PreCommitCallback GetSavePreCommitCallback() {
    std::scoped_lock lk{g_pre_commit_mutex};
    return g_pre_commit_callback;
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

} // Anonymous namespace

void SetSavePreCommitCallback(PreCommitCallback cb) {
    std::scoped_lock lk{g_pre_commit_mutex};
    g_pre_commit_callback = std::move(cb);
}

struct TransactionalSaveDirectory::TransactionState {
    std::mutex mutex;
    std::filesystem::path live_dir;
    std::filesystem::path journal_dir;
    std::filesystem::path work_dir;
    std::filesystem::path prev_dir;
    std::filesystem::path committing_marker;
    std::string live_dir_utf8;
    std::string work_dir_utf8;
    RealVfsFilesystem* backing_vfs{};
    RealVfsFilesystem live_vfs;
    RealVfsFilesystem work_vfs;
    SaveTransactionMeta meta{};
    std::shared_ptr<std::atomic_bool> writeback_failed{std::make_shared<std::atomic_bool>(false)};
    bool dirty{};
    bool prepared{};
    bool prepared_had_prev{};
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
        live_dir_utf8 = PathToForwardUTF8(live_dir);
        work_dir_utf8 = PathToForwardUTF8(work_dir);

        RecoverOnOpenLocked();
    }

    void RecoverOnOpenLocked() {
        std::error_code ec;
        const bool has_committing = std::filesystem::exists(committing_marker, ec);
        const bool has_live = std::filesystem::exists(live_dir, ec);
        const bool has_prev = std::filesystem::exists(prev_dir, ec);
        const bool has_work = std::filesystem::exists(work_dir, ec);

        if (has_committing) {
            if (!has_live) {
                if (has_prev) {
                    std::filesystem::rename(prev_dir, live_dir, ec);
                } else if (has_work) {
                    std::filesystem::rename(work_dir, live_dir, ec);
                }
            }
            if (std::filesystem::exists(live_dir, ec)) {
                std::filesystem::remove(committing_marker, ec);
                FS::RemoveDirRecursively(prev_dir);
                FS::RemoveDirRecursively(work_dir);
            }
        } else {
            if (has_work) {
                FS::RemoveDirRecursively(work_dir);
            }
            if (has_prev) {
                if (!has_live) {
                    std::filesystem::rename(prev_dir, live_dir, ec);
                } else {
                    FS::RemoveDirRecursively(prev_dir);
                }
            }
        }
    }

    const std::string& ActiveBaseUtf8Locked() const {
        return dirty ? work_dir_utf8 : live_dir_utf8;
    }

    RealVfsFilesystem& ActiveVfsLocked() {
        return dirty ? work_vfs : live_vfs;
    }

    std::string ActiveDirUtf8Locked(std::string_view rel_path) const {
        return JoinRelPath(ActiveBaseUtf8Locked(), rel_path);
    }

    std::string ActiveFileUtf8Locked(std::string_view rel_path) const {
        return JoinRelPath(ActiveBaseUtf8Locked(), rel_path);
    }

    std::filesystem::path WorkTargetPath(std::string_view rel_path) const {
        if (rel_path.empty()) {
            return work_dir;
        }
        return work_dir / FS::ToU8String(rel_path);
    }

    bool CloseLiveHandlesLocked() {
        bool ok = live_vfs.CloseFilesUnderPath(live_dir_utf8);
        if (backing_vfs != nullptr) {
            ok = backing_vfs->CloseFilesUnderPath(live_dir_utf8) && ok;
        }
        return ok;
    }

    bool EnsureWorkingTreeLocked() {
        if (dirty) {
            return true;
        }
        if (!CloseLiveHandlesLocked()) {
            writeback_failed->store(true);
            return false;
        }
        if (!FS::CreateDirs(journal_dir)) {
            return false;
        }
        FS::RemoveDirRecursively(work_dir);

        std::error_code ec;
        if (std::filesystem::exists(live_dir, ec)) {
            std::filesystem::copy(live_dir, work_dir, std::filesystem::copy_options::recursive, ec);
            if (ec) {
                LOG_ERROR(Service_FS, "Failed to clone save directory {} to {}: {}", live_dir_utf8,
                          work_dir_utf8, ec.message());
                FS::RemoveDirRecursively(work_dir);
                return false;
            }
        } else if (!FS::CreateDirs(work_dir)) {
            return false;
        }

        dirty = true;
        ++generation;
        return true;
    }

    Result PrepareCommitLocked() {
        if (writeback_failed->load()) {
            return ResultUnknown;
        }
        if (!dirty) {
            return ResultSuccess;
        }
        if (prepared) {
            return ResultSuccess;
        }

        bool close_ok = work_vfs.CloseFilesUnderPath(work_dir_utf8);
        close_ok = CloseLiveHandlesLocked() && close_ok;
        if (!close_ok) {
            writeback_failed->store(true);
            return ResultUnknown;
        }

        std::error_code ec;
        if (!std::filesystem::exists(work_dir, ec) || ec) {
            return ResultUnknown;
        }

        const bool had_live = std::filesystem::exists(live_dir, ec);
        if (ec) {
            return ResultUnknown;
        }

        if (auto cb = GetSavePreCommitCallback(); cb && had_live) {
            cb(live_dir, meta);
        }

        if (!FS::CreateDirs(journal_dir)) {
            return ResultUnknown;
        }
        {
            FS::IOFile marker{committing_marker, FS::FileAccessMode::Write};
            if (!marker.IsOpen() || !marker.Close()) {
                return ResultUnknown;
            }
        }

        FS::RemoveDirRecursively(prev_dir);

        if (had_live) {
            std::filesystem::rename(live_dir, prev_dir, ec);
            if (ec) {
                std::error_code cleanup_ec;
                std::filesystem::remove(committing_marker, cleanup_ec);
                return ResultUnknown;
            }
        }

        std::filesystem::rename(work_dir, live_dir, ec);
        if (ec) {
            if (had_live) {
                std::error_code restore_ec;
                std::filesystem::rename(prev_dir, live_dir, restore_ec);
            }
            std::error_code cleanup_ec;
            std::filesystem::remove(committing_marker, cleanup_ec);
            return ResultUnknown;
        }

        prepared_had_prev = had_live;
        prepared = true;
        return ResultSuccess;
    }

    void FinalizeCommitLocked() {
        if (!prepared) {
            return;
        }
        std::error_code ec;
        std::filesystem::remove(committing_marker, ec);
        FS::RemoveDirRecursively(prev_dir);
        prepared = false;
        prepared_had_prev = false;
        dirty = false;
        ++generation;
    }

    void RevertPreparedCommitLocked() {
        if (!prepared) {
            return;
        }
        CloseLiveHandlesLocked();
        std::error_code ec;
        std::filesystem::rename(live_dir, work_dir, ec);
        if (prepared_had_prev) {
            std::filesystem::rename(prev_dir, live_dir, ec);
        }
        std::filesystem::remove(committing_marker, ec);
        prepared = false;
        prepared_had_prev = false;
        ++generation;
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
        auto file = ResolveFileLocked();
        return file ? file->GetSize() : 0;
    }

    std::size_t GetHeldSizeInRange(std::size_t offset, std::size_t length) const override {
        std::scoped_lock lk{state->mutex};
        auto file = ResolveFileLocked();
        return file ? file->GetHeldSizeInRange(offset, length) : 0;
    }

    bool Resize(std::size_t new_size) override {
        if (!IsWritable()) {
            return false;
        }
        std::scoped_lock lk{state->mutex};
        if (!state->EnsureWorkingTreeLocked()) {
            return false;
        }
        auto file = ResolveFileLocked();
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
        auto file = ResolveFileLocked();
        return file ? file->Read(data, length, offset) : 0;
    }

    std::size_t Write(const u8* data, std::size_t length, std::size_t offset) override {
        if (!IsWritable()) {
            return 0;
        }
        std::scoped_lock lk{state->mutex};
        if (!state->EnsureWorkingTreeLocked()) {
            return 0;
        }
        auto file = ResolveFileLocked();
        return file ? file->Write(data, length, offset) : 0;
    }

    bool Flush() override {
        if (!IsWritable()) {
            return true;
        }
        std::scoped_lock lk{state->mutex};
        if (cached_file && cached_generation == state->generation) {
            return cached_file->Flush();
        }
        return !state->writeback_failed->load();
    }

    bool Rename(std::string_view name) override {
        if (!IsWritable() || !IsSingleEntryName(name)) {
            return false;
        }
        std::scoped_lock lk{state->mutex};
        if (!state->EnsureWorkingTreeLocked()) {
            return false;
        }
        auto file = ResolveFileLocked();
        if (!file || !file->Rename(name)) {
            return false;
        }
        rel_path = JoinRelPath(ExtractParentRel(rel_path), name);
        cached_file.reset();
        return true;
    }

    std::string GetFullPath() const override {
        std::scoped_lock lk{state->mutex};
        return state->ActiveFileUtf8Locked(rel_path);
    }

private:
    VirtualFile ResolveFileLocked() const {
        if (!cached_file || cached_generation != state->generation) {
            cached_file = state->ActiveVfsLocked().OpenFile(state->ActiveFileUtf8Locked(rel_path),
                                                           perms);
            cached_generation = state->generation;
        }
        return cached_file;
    }

    std::shared_ptr<TransactionalSaveDirectory::TransactionState> state;
    std::string rel_path;
    OpenMode perms;
    mutable VirtualFile cached_file;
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
        }
    }

    return std::make_shared<TransactionalSaveDirectory>(std::move(state), std::string{}, perms);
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
    const auto full_path = state->ActiveFileUtf8Locked(*resolved);
    if (state->ActiveVfsLocked().GetEntryType(full_path) != VfsEntryType::File) {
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
    const auto full_path = state->ActiveDirUtf8Locked(*resolved);
    if (state->ActiveVfsLocked().GetEntryType(full_path) != VfsEntryType::Directory) {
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
    if (!state->EnsureWorkingTreeLocked()) {
        return nullptr;
    }
    auto root_dir = state->work_vfs.OpenDirectory(state->work_dir_utf8, perms);
    if (!root_dir || !root_dir->CreateFileRelative(*resolved)) {
        return nullptr;
    }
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
    if (!state->EnsureWorkingTreeLocked()) {
        return nullptr;
    }
    auto root_dir = state->work_vfs.OpenDirectory(state->work_dir_utf8, perms);
    if (!root_dir || !root_dir->CreateDirectoryRelative(*resolved)) {
        return nullptr;
    }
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
    if (!state->EnsureWorkingTreeLocked()) {
        return false;
    }
    const auto target_utf8 = state->ActiveDirUtf8Locked(*resolved);
    state->work_vfs.CloseFilesUnderPath(target_utf8);
    return FS::RemoveDirRecursively(state->WorkTargetPath(*resolved));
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
    if (!state->EnsureWorkingTreeLocked()) {
        return false;
    }
    const auto target_utf8 = state->ActiveDirUtf8Locked(*resolved);
    state->work_vfs.CloseFilesUnderPath(target_utf8);
    const auto target_path = state->WorkTargetPath(*resolved);
    if (!FS::IsDir(target_path)) {
        return false;
    }
    return FS::RemoveDirRecursively(target_path) && FS::CreateDirs(target_path);
}

std::vector<VirtualFile> TransactionalSaveDirectory::GetFiles() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    const auto dir = state->ActiveVfsLocked().OpenDirectory(state->ActiveDirUtf8Locked(rel_path),
                                                            OpenMode::Read);
    if (!dir) {
        return {};
    }
    auto raw_files = dir->GetFiles();
    std::vector<VirtualFile> out;
    out.reserve(raw_files.size());
    for (const auto& f : raw_files) {
        out.emplace_back(
            std::make_shared<TransactionalSaveFile>(state, JoinRelPath(rel_path, f->GetName()),
                                                    perms));
    }
    return out;
}

FileTimeStampRaw TransactionalSaveDirectory::GetFileTimeStamp(std::string_view path) const {
    const auto resolved = ResolveRelativePath(rel_path, path);
    if (!resolved || resolved->empty()) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    const auto dir =
        state->ActiveVfsLocked().OpenDirectory(state->ActiveBaseUtf8Locked(), OpenMode::Read);
    return dir ? dir->GetFileTimeStamp(*resolved) : FileTimeStampRaw{};
}

std::vector<VirtualDir> TransactionalSaveDirectory::GetSubdirectories() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    const auto dir = state->ActiveVfsLocked().OpenDirectory(state->ActiveDirUtf8Locked(rel_path),
                                                            OpenMode::Read);
    if (!dir) {
        return {};
    }
    auto raw_dirs = dir->GetSubdirectories();
    std::vector<VirtualDir> out;
    out.reserve(raw_dirs.size());
    for (const auto& d : raw_dirs) {
        out.emplace_back(std::make_shared<TransactionalSaveDirectory>(
            state, JoinRelPath(rel_path, d->GetName()), perms));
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
    if (!state->EnsureWorkingTreeLocked()) {
        return false;
    }
    const auto target_utf8 = state->ActiveDirUtf8Locked(*resolved);
    state->work_vfs.CloseFilesUnderPath(target_utf8);
    return FS::RemoveDir(state->WorkTargetPath(*resolved));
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
    if (!state->EnsureWorkingTreeLocked()) {
        return ResultUnknown;
    }
    auto root_dir = state->work_vfs.OpenDirectory(state->work_dir_utf8, perms);
    if (!root_dir) {
        return ResultUnknown;
    }
    return root_dir->DeleteFileWithResult(*resolved);
}

bool TransactionalSaveDirectory::Rename(std::string_view name) {
    if (!IsWritable() || rel_path.empty() || !IsSingleEntryName(name)) {
        return false;
    }
    const auto new_rel = JoinRelPath(ExtractParentRel(rel_path), name);
    std::scoped_lock lk{state->mutex};
    if (!state->EnsureWorkingTreeLocked()) {
        return false;
    }
    const auto src_utf8 = state->ActiveDirUtf8Locked(rel_path);
    state->work_vfs.CloseFilesUnderPath(src_utf8);
    if (!FS::RenameDir(state->WorkTargetPath(rel_path), state->WorkTargetPath(new_rel))) {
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
    if (!state->EnsureWorkingTreeLocked()) {
        return false;
    }
    const auto src_utf8 = state->ActiveDirUtf8Locked(*resolved_src);
    state->work_vfs.CloseFilesUnderPath(src_utf8);
    return FS::RenameDir(state->WorkTargetPath(*resolved_src),
                          state->WorkTargetPath(*resolved_dest));
}

std::string TransactionalSaveDirectory::GetFullPath() const {
    std::scoped_lock lk{state->mutex};
    return state->ActiveDirUtf8Locked(rel_path);
}

std::map<std::string, VfsEntryType, std::less<>> TransactionalSaveDirectory::GetEntries() const {
    if (perms == OpenMode::AllowAppend) {
        return {};
    }
    std::scoped_lock lk{state->mutex};
    const auto dir = state->ActiveVfsLocked().OpenDirectory(state->ActiveDirUtf8Locked(rel_path),
                                                            OpenMode::Read);
    return dir ? dir->GetEntries() : std::map<std::string, VfsEntryType, std::less<>>{};
}

Result TransactionalSaveDirectory::CommitDirectory() {
    std::scoped_lock lk{state->mutex};
    const Result prep = state->PrepareCommitLocked();
    if (prep != ResultSuccess) {
        return prep;
    }
    state->FinalizeCommitLocked();
    return ResultSuccess;
}

Result TransactionalSaveDirectory::RollbackDirectory() {
    std::scoped_lock lk{state->mutex};
    if (state->prepared) {
        state->RevertPreparedCommitLocked();
    }
    state->work_vfs.CloseFilesUnderPath(state->work_dir_utf8);
    FS::RemoveDirRecursively(state->work_dir);
    state->dirty = false;
    state->writeback_failed->store(false);
    ++state->generation;
    return ResultSuccess;
}

Result TransactionalSaveDirectory::PrepareCommit() {
    std::scoped_lock lk{state->mutex};
    return state->PrepareCommitLocked();
}

void TransactionalSaveDirectory::FinalizeCommit() {
    std::scoped_lock lk{state->mutex};
    state->FinalizeCommitLocked();
}

void TransactionalSaveDirectory::RevertPreparedCommit() {
    std::scoped_lock lk{state->mutex};
    state->RevertPreparedCommitLocked();
}

const std::filesystem::path& TransactionalSaveDirectory::GetLivePath() const {
    return state->live_dir;
}

bool TransactionalSaveDirectory::IsDirty() const {
    std::scoped_lock lk{state->mutex};
    return state->dirty;
}

} // namespace FileSys
