// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/save_vault.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <ctime>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <span>
#include <stop_token>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <zstd.h>

#include "common/fs/file.h"
#include "common/fs/fs_types.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/zstd_compression.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifdef DeleteFile
#undef DeleteFile
#endif
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#ifdef CopyFile
#undef CopyFile
#endif
#ifdef MoveFile
#undef MoveFile
#endif
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Common::SaveVault {

namespace fs = std::filesystem;

namespace {

constexpr u64 HourMs = 3'600'000ULL;
constexpr u64 DayMs = 24ULL * HourMs;
constexpr u64 WeekMs = 7ULL * DayMs;
constexpr std::size_t KeepNewestUnpinned = 5;

constexpr u64 MaxSnapshotFileBytes = 512ULL * 1024ULL * 1024ULL;
constexpr u64 MaxSnapshotTotalBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
constexpr std::size_t MaxSnapshotFiles = 65536;
constexpr std::size_t MaxSnapshotEmptyDirs = 65536;
constexpr u64 MaxManifestFileBytes = 64ULL * 1024ULL * 1024ULL;
constexpr std::string_view SaveSizeMetadataFileName = ".yuzu_save_size";

std::mutex g_test_hooks_mutex;
std::function<void()> g_live_read_hook_for_test;
std::function<void()> g_pre_verify_hook_for_test;
std::function<void()> g_post_swap_hook_for_test;
std::function<bool(const fs::path&)> g_sync_directory_hook_for_test;
std::optional<u64> g_max_snapshot_file_bytes_for_test;
std::optional<u64> g_max_manifest_file_bytes_for_test;

u64 EffectiveMaxSnapshotFileBytes() {
    std::scoped_lock lk{g_test_hooks_mutex};
    return g_max_snapshot_file_bytes_for_test.value_or(MaxSnapshotFileBytes);
}

u64 EffectiveMaxManifestFileBytes() {
    std::scoped_lock lk{g_test_hooks_mutex};
    return g_max_manifest_file_bytes_for_test.value_or(MaxManifestFileBytes);
}

u64 MaxCompressedBlobBytesForRawCap(u64 raw_cap) {
    const u64 fallback_overhead = (raw_cap >> 7) + 65536ULL;
    const u64 fallback_bound =
        raw_cap <= (std::numeric_limits<u64>::max)() - fallback_overhead
            ? (raw_cap + fallback_overhead)
            : (std::numeric_limits<u64>::max)();
    if (raw_cap <= static_cast<u64>((std::numeric_limits<std::size_t>::max)() >> 1)) {
        const u64 zstd_bound =
            static_cast<u64>(ZSTD_compressBound(static_cast<std::size_t>(raw_cap)));
        return std::max(fallback_bound, zstd_bound);
    }
    return fallback_bound;
}

std::optional<u64> TryParseHexTitleId16(std::string_view text) {
    if (text.size() != 16) {
        return std::nullopt;
    }
    u64 value = 0;
    for (const unsigned char ch : text) {
        u64 nibble = 0;
        if (ch >= '0' && ch <= '9') {
            nibble = static_cast<u64>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            nibble = static_cast<u64>(10 + (ch - 'a'));
        } else if (ch >= 'A' && ch <= 'F') {
            nibble = static_cast<u64>(10 + (ch - 'A'));
        } else {
            return std::nullopt;
        }
        value = (value << 4) | nibble;
    }
    if (value == 0) {
        return std::nullopt;
    }
    return value;
}

std::atomic<u64> g_temp_nonce{1};

u64 NextNonce() {
    const auto ticks = static_cast<u64>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    return ticks ^ (g_temp_nonce.fetch_add(1, std::memory_order_relaxed) * 0x9e3779b97f4a7c15ULL);
}

u64 CurrentEpochMs() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

bool IsValidScopeId(std::string_view scope_id) {
    if (scope_id.empty() || scope_id == "." || scope_id == "..") {
        return false;
    }
    for (const unsigned char ch : scope_id) {
        if (ch == '/' || ch == '\\' || ch == ':' || ch < 0x20 || ch == 0x7f) {
            return false;
        }
    }
    return true;
}

bool IsValidSnapshotId(std::string_view snapshot_id) {
    if (snapshot_id.empty() || snapshot_id == "." || snapshot_id == "..") {
        return false;
    }
    for (const unsigned char ch : snapshot_id) {
        if (ch == '/' || ch == '\\' || ch == ':' || ch < 0x20 || ch == 0x7f) {
            return false;
        }
    }
    return true;
}

bool IsValidBlobHash(std::string_view hash) {
    if (hash.size() != 64) {
        return false;
    }
    return std::ranges::all_of(hash, [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

bool IsSafeRelativePath(std::string_view rel_path) {
    if (rel_path.empty() || rel_path.front() == '/' || rel_path.find('\\') != std::string_view::npos ||
        rel_path.find(':') != std::string_view::npos ||
        rel_path.find('\0') != std::string_view::npos) {
        return false;
    }
    std::size_t start = 0;
    while (start <= rel_path.size()) {
        const std::size_t slash = rel_path.find('/', start);
        const std::string_view comp =
            slash == std::string_view::npos ? rel_path.substr(start) : rel_path.substr(start, slash - start);
        if (comp.empty() || comp == "." || comp == "..") {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

bool EndsWithCaseInsensitive(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) {
        return false;
    }
    const std::string_view tail = text.substr(text.size() - suffix.size());
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(tail[i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool ShouldSkipSaveEntry(const fs::path& rel_path) {
    for (const auto& part : rel_path) {
        const std::string utf8 = Common::FS::PathToUTF8String(part);
        if (utf8 == ".lichii_save_journal" || utf8.starts_with(".vault_restore_")) {
            return true;
        }
    }
    const std::string filename = Common::FS::PathToUTF8String(rel_path.filename());
    if (filename == SaveSizeMetadataFileName) {
        return true;
    }
    return EndsWithCaseInsensitive(filename, ".tmp");
}

std::string CanonicalPathKey(const fs::path& raw_path) {
    if (raw_path.empty()) {
        return {};
    }
    std::error_code canon_ec;
    fs::path resolved = fs::weakly_canonical(raw_path, canon_ec);
    if (canon_ec || resolved.empty()) {
        std::error_code abs_ec;
        const fs::path abs_path = fs::absolute(raw_path, abs_ec);
        if (!abs_ec && !abs_path.empty()) {
            resolved = abs_path.lexically_normal();
        } else {
            resolved = raw_path.lexically_normal();
        }
    } else {
        resolved = resolved.lexically_normal();
    }
    resolved = Common::FS::RemoveTrailingSeparators(resolved);
#ifdef _WIN32
    std::wstring wide = resolved.native();
    if (!wide.empty()) {
        if (wide.starts_with(L"\\\\?\\") && wide.size() >= 6 && wide[5] == L':') {
            wide.erase(0, 4);
        }
        std::ranges::replace(wide, L'/', L'\\');
        while (wide.size() > 1 && wide.back() == L'\\' &&
               !(wide.size() == 3 && wide[1] == L':')) {
            wide.pop_back();
        }
        const int mapped_len =
            LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.data(),
                          static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr, 0);
        if (mapped_len > 0) {
            std::wstring lowered(static_cast<std::size_t>(mapped_len), L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.data(),
                              static_cast<int>(wide.size()), lowered.data(), mapped_len, nullptr,
                              nullptr, 0) == mapped_len) {
                wide = std::move(lowered);
            }
        }
    }
    return Common::FS::PathToUTF8String(fs::path{std::move(wide)});
#else
    return Common::FS::PathToUTF8String(resolved);
#endif
}

std::string Sha256Hex(std::span<const u8> data) {
    std::array<u8, 32> digest{};
    unsigned int digest_len = 0;
    const u8 dummy = 0;
    const u8* ptr = data.empty() ? &dummy : data.data();
    if (EVP_Digest(ptr, data.size(), digest.data(), &digest_len, EVP_sha256(), nullptr) != 1 ||
        digest_len != digest.size()) {
        return {};
    }
    return Common::HexToString(digest, false);
}

std::string ComputeTreeHash(const std::vector<FileEntry>& files,
                            const std::vector<std::string>& empty_dirs = {}) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr) {
        return {};
    }
    SCOPE_EXIT {
        EVP_MD_CTX_free(ctx);
    };
    if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
        return {};
    }
    std::vector<const FileEntry*> sorted;
    sorted.reserve(files.size());
    for (const auto& entry : files) {
        sorted.push_back(&entry);
    }
    std::ranges::sort(sorted, [](const FileEntry* a, const FileEntry* b) {
        return std::tie(a->rel_path, a->size, a->hash) < std::tie(b->rel_path, b->size, b->hash);
    });
    constexpr char sep = '\0';
    constexpr char nl = '\n';
    for (const FileEntry* entry : sorted) {
        const std::string size_str = fmt::format("{}", entry->size);
        if (EVP_DigestUpdate(ctx, entry->rel_path.data(), entry->rel_path.size()) != 1 ||
            EVP_DigestUpdate(ctx, &sep, 1) != 1 ||
            EVP_DigestUpdate(ctx, size_str.data(), size_str.size()) != 1 ||
            EVP_DigestUpdate(ctx, &sep, 1) != 1 ||
            EVP_DigestUpdate(ctx, entry->hash.data(), entry->hash.size()) != 1 ||
            EVP_DigestUpdate(ctx, &nl, 1) != 1) {
            return {};
        }
    }
    if (!empty_dirs.empty()) {
        std::vector<const std::string*> sorted_dirs;
        sorted_dirs.reserve(empty_dirs.size());
        for (const auto& dir_rel : empty_dirs) {
            sorted_dirs.push_back(&dir_rel);
        }
        std::ranges::sort(sorted_dirs, [](const std::string* a, const std::string* b) {
            return *a < *b;
        });
        constexpr std::array<char, 3> dir_prefix{'\0', 'D', '\0'};
        for (const std::string* dir_rel : sorted_dirs) {
            if (EVP_DigestUpdate(ctx, dir_prefix.data(), dir_prefix.size()) != 1 ||
                EVP_DigestUpdate(ctx, dir_rel->data(), dir_rel->size()) != 1 ||
                EVP_DigestUpdate(ctx, &nl, 1) != 1) {
                return {};
            }
        }
    }
    std::array<u8, 32> digest{};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(ctx, digest.data(), &digest_len) != 1 || digest_len != digest.size()) {
        return {};
    }
    return Common::HexToString(digest, false);
}

std::string TriggerToString(Trigger trigger) {
    switch (trigger) {
    case Trigger::AutoCommit:
        return "AutoCommit";
    case Trigger::PreRestore:
        return "PreRestore";
    case Trigger::Manual:
        return "Manual";
    }
    return "Manual";
}

std::optional<Trigger> TriggerFromString(std::string_view text) {
    if (text == "AutoCommit") {
        return Trigger::AutoCommit;
    }
    if (text == "PreRestore") {
        return Trigger::PreRestore;
    }
    if (text == "Manual") {
        return Trigger::Manual;
    }
    return std::nullopt;
}

std::string FormatTimestampUtc(u64 timestamp_ms) {
    const std::time_t secs = static_cast<std::time_t>(timestamp_ms / 1000ULL);
    const u64 ms = timestamp_ms % 1000ULL;
    std::tm utc_tm{};
#ifdef _WIN32
    if (gmtime_s(&utc_tm, &secs) != 0) {
        return fmt::format("19700101_000000_{:03}", ms);
    }
#else
    if (gmtime_r(&secs, &utc_tm) == nullptr) {
        return fmt::format("19700101_000000_{:03}", ms);
    }
#endif
    return fmt::format("{:04}{:02}{:02}_{:02}{:02}{:02}_{:03}", utc_tm.tm_year + 1900,
                       utc_tm.tm_mon + 1, utc_tm.tm_mday, utc_tm.tm_hour, utc_tm.tm_min,
                       utc_tm.tm_sec, ms);
}

bool ReadFileBytes(const fs::path& path, std::vector<u8>& out,
                   u64 max_bytes = MaxSnapshotFileBytes) {
    out.clear();
#ifdef _WIN32
    const HANDLE handle =
        CreateFileW(path.c_str(), GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    SCOPE_EXIT {
        CloseHandle(handle);
    };
    LARGE_INTEGER file_size{};
    if (GetFileSizeEx(handle, &file_size) != 0 && file_size.QuadPart >= 0) {
        const u64 sz = static_cast<u64>(file_size.QuadPart);
        if (sz > max_bytes ||
            sz > static_cast<u64>((std::numeric_limits<std::size_t>::max)())) {
            return false;
        }
        out.reserve(static_cast<std::size_t>(sz));
    }
    std::array<u8, 65536> chunk{};
    while (true) {
        DWORD read_bytes = 0;
        if (ReadFile(handle, chunk.data(), static_cast<DWORD>(chunk.size()), &read_bytes,
                     nullptr) == 0) {
            out.clear();
            return false;
        }
        if (read_bytes == 0) {
            break;
        }
        if (out.size() > max_bytes || read_bytes > (max_bytes - out.size())) {
            out.clear();
            return false;
        }
        out.insert(out.end(), chunk.begin(),
                   chunk.begin() + static_cast<std::ptrdiff_t>(read_bytes));
    }
    return true;
#else
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Read,
                            Common::FS::FileType::BinaryFile,
                            Common::FS::FileShareFlag::ShareReadWrite);
    if (!file.IsOpen()) {
        return false;
    }
    const u64 initial_size = file.GetSize();
    if (initial_size > max_bytes ||
        initial_size > static_cast<u64>((std::numeric_limits<std::size_t>::max)())) {
        return false;
    }
    out.reserve(static_cast<std::size_t>(initial_size));
    std::array<u8, 65536> chunk{};
    while (true) {
        const std::size_t read_bytes = file.ReadSpan<u8>(chunk);
        if (read_bytes > 0) {
            if (out.size() > max_bytes || read_bytes > (max_bytes - out.size())) {
                out.clear();
                return false;
            }
            out.insert(out.end(), chunk.begin(),
                       chunk.begin() + static_cast<std::ptrdiff_t>(read_bytes));
        }
        if (read_bytes < chunk.size()) {
            break;
        }
    }
    return !file.HasError();
#endif
}

bool SyncDirectoryPath(const fs::path& dir_path) {
    if (dir_path.empty()) {
        return true;
    }
    std::function<bool(const fs::path&)> test_hook;
    {
        std::scoped_lock lk{g_test_hooks_mutex};
        test_hook = g_sync_directory_hook_for_test;
    }
    if (test_hook) {
        return test_hook(dir_path);
    }
    std::error_code dir_ec;
    if (!fs::is_directory(dir_path, dir_ec) || dir_ec) {
        return false;
    }
#ifdef _WIN32
    const HANDLE handle = CreateFileW(
        dir_path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD open_err = GetLastError();
        return open_err == ERROR_ACCESS_DENIED || open_err == ERROR_INVALID_FUNCTION ||
               open_err == ERROR_NOT_SUPPORTED;
    }
    SCOPE_EXIT {
        CloseHandle(handle);
    };
    if (FlushFileBuffers(handle) != 0) {
        return true;
    }
    const DWORD flush_err = GetLastError();
    return flush_err == ERROR_ACCESS_DENIED || flush_err == ERROR_INVALID_FUNCTION ||
           flush_err == ERROR_NOT_SUPPORTED;
#else
    auto is_ignorable_dir_sync_errno = [](int err_code) noexcept {
        if (err_code == EINVAL || err_code == ENOTSUP || err_code == EROFS || err_code == EBADF) {
            return true;
        }
#if defined(EOPNOTSUPP) && (!defined(ENOTSUP) || EOPNOTSUPP != ENOTSUP)
        if (err_code == EOPNOTSUPP) {
            return true;
        }
#endif
        return false;
    };
    int fd = -1;
    do {
        fd = ::open(dir_path.c_str(), O_RDONLY | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return is_ignorable_dir_sync_errno(errno);
    }
    SCOPE_EXIT {
        ::close(fd);
    };
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc < 0 && errno == EINTR);
    if (rc == 0) {
        return true;
    }
    return is_ignorable_dir_sync_errno(errno);
#endif
}

bool EnsureDirectoriesSynced(const fs::path& dir_path) {
    if (dir_path.empty()) {
        return true;
    }
    const fs::path norm_dir = Common::FS::RemoveTrailingSeparators(dir_path);
    if (norm_dir.empty()) {
        return true;
    }
    std::vector<fs::path> missing_dirs;
    fs::path existing_ancestor;
    fs::path cursor = norm_dir;
    while (!cursor.empty()) {
        std::error_code probe_ec;
        const bool cursor_exists = fs::exists(cursor, probe_ec);
        if (probe_ec) {
            return false;
        }
        if (cursor_exists) {
            std::error_code is_dir_ec;
            if (!fs::is_directory(cursor, is_dir_ec) || is_dir_ec) {
                return false;
            }
            existing_ancestor = cursor;
            break;
        }
        missing_dirs.push_back(cursor);
        const fs::path parent = cursor.parent_path();
        if (parent == cursor) {
            break;
        }
        cursor = parent;
    }
    if (missing_dirs.empty()) {
        return true;
    }
    std::error_code mkdir_ec;
    fs::create_directories(norm_dir, mkdir_ec);
    if (mkdir_ec) {
        return false;
    }
    if (!existing_ancestor.empty() && !SyncDirectoryPath(existing_ancestor)) {
        return false;
    }
    for (auto it = missing_dirs.rbegin(); it != missing_dirs.rend(); ++it) {
        if (!SyncDirectoryPath(*it)) {
            return false;
        }
    }
    return true;
}

bool SyncDirectoryTree(const fs::path& root_dir) {
    std::error_code exists_ec;
    if (root_dir.empty() || !fs::exists(root_dir, exists_ec) || exists_ec) {
        return true;
    }
    if (!SyncDirectoryPath(root_dir)) {
        return false;
    }
    std::error_code iter_ec;
    for (fs::recursive_directory_iterator it(root_dir, iter_ec), end; it != end && !iter_ec;
         it.increment(iter_ec)) {
        std::error_code st_ec;
        const fs::file_status st = it->symlink_status(st_ec);
        if (st_ec) {
            return false;
        }
        if (!fs::is_symlink(st) && fs::is_directory(st)) {
            if (!SyncDirectoryPath(it->path())) {
                return false;
            }
        }
    }
    return !iter_ec;
}

bool WriteBytesAtomic(const fs::path& dest_path, std::span<const u8> bytes) {
    const fs::path parent_dir = dest_path.parent_path();
    if (!EnsureDirectoriesSynced(parent_dir)) {
        return false;
    }
    const fs::path tmp_path = parent_dir /
                              Common::FS::ToU8String(fmt::format(
                                  "{}.tmp.{:016x}",
                                  Common::FS::PathToUTF8String(dest_path.filename()), NextNonce()));
    {
        Common::FS::IOFile file(tmp_path, Common::FS::FileAccessMode::Write,
                                Common::FS::FileType::BinaryFile);
        if (!file.IsOpen()) {
            return false;
        }
        if (!bytes.empty() && file.WriteSpan<u8>(bytes) != bytes.size()) {
            file.Close();
            std::error_code rm_ec;
            fs::remove(tmp_path, rm_ec);
            return false;
        }
        const bool committed = file.Commit();
        const bool closed = file.Close();
        if (!committed || !closed) {
            std::error_code rm_ec;
            fs::remove(tmp_path, rm_ec);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp_path, dest_path, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp_path, rm_ec);
        return false;
    }
    return SyncDirectoryPath(parent_dir);
}

bool WriteStringAtomic(const fs::path& dest_path, std::string_view text) {
    const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()), text.size());
    return WriteBytesAtomic(dest_path, bytes);
}

void RunLiveReadHookForTest() {
    std::function<void()> hook;
    {
        std::scoped_lock lk{g_test_hooks_mutex};
        hook = g_live_read_hook_for_test;
    }
    if (hook) {
        hook();
    }
}

void RunPreVerifyHookForTest() {
    std::function<void()> hook;
    {
        std::scoped_lock lk{g_test_hooks_mutex};
        hook = g_pre_verify_hook_for_test;
    }
    if (hook) {
        hook();
    }
}

void RunPostSwapHookForTest() {
    std::function<void()> hook;
    {
        std::scoped_lock lk{g_test_hooks_mutex};
        hook = g_post_swap_hook_for_test;
    }
    if (hook) {
        hook();
    }
}

struct RawCapturedFile {
    std::string rel_path;
    std::vector<u8> bytes;
};

struct RawLiveCapture {
    bool valid_dir = false;
    u64 total_bytes = 0;
    std::vector<RawCapturedFile> files;
    std::vector<std::string> empty_dirs;
};

struct FinalizedCapturedFile {
    FileEntry entry;
    std::vector<u8> bytes;
};

struct FinalizedLiveTree {
    std::vector<FinalizedCapturedFile> files;
    std::vector<FileEntry> entries;
    std::vector<std::string> empty_dirs;
    u64 total_bytes = 0;
    std::string tree_hash;
};

void InsertAncestorDirs(std::string_view rel_path, std::unordered_set<std::string>& non_empty) {
    std::size_t pos = 0;
    while (true) {
        const std::size_t slash = rel_path.find('/', pos);
        if (slash == std::string_view::npos) {
            break;
        }
        non_empty.emplace(rel_path.substr(0, slash));
        pos = slash + 1;
    }
}

bool CaptureLiveSaveDirLocked(const fs::path& live_save_dir, RawLiveCapture& out,
                              std::stop_token stop_token = {}) {
    out = {};
    std::error_code exists_ec;
    if (live_save_dir.empty() || !fs::exists(live_save_dir, exists_ec) || exists_ec) {
        return false;
    }
    std::error_code is_dir_ec;
    if (!fs::is_directory(live_save_dir, is_dir_ec) || is_dir_ec) {
        return false;
    }
    out.valid_dir = true;

    std::vector<std::string> all_dirs;
    std::error_code iter_ec;
    for (fs::recursive_directory_iterator it(live_save_dir, iter_ec), end; it != end && !iter_ec;
         it.increment(iter_ec)) {
        if (stop_token.stop_requested()) {
            return false;
        }
        const fs::path rel = it->path().lexically_relative(live_save_dir);
        if (ShouldSkipSaveEntry(rel)) {
            std::error_code skip_dir_ec;
            if (it->is_directory(skip_dir_ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        std::error_code status_ec;
        const fs::file_status st = it->symlink_status(status_ec);
        if (status_ec) {
            return false;
        }
        if (fs::is_symlink(st)) {
            continue;
        }
        const std::string rel_utf8 = Common::FS::ToUTF8String(rel.generic_u8string());
        if (!IsSafeRelativePath(rel_utf8)) {
            return false;
        }
        if (fs::is_directory(st)) {
            all_dirs.push_back(rel_utf8);
            continue;
        }
        if (!fs::is_regular_file(st)) {
            continue;
        }
        if (out.files.size() >= MaxSnapshotFiles) {
            return false;
        }
        const u64 max_file_bytes = EffectiveMaxSnapshotFileBytes();
        std::vector<u8> bytes;
        if (!ReadFileBytes(it->path(), bytes, max_file_bytes)) {
            return false;
        }
        const u64 file_size = static_cast<u64>(bytes.size());
        if (file_size > MaxSnapshotTotalBytes - out.total_bytes) {
            return false;
        }
        out.total_bytes += file_size;
        out.files.push_back(RawCapturedFile{
            .rel_path = rel_utf8,
            .bytes = std::move(bytes),
        });
    }
    if (iter_ec) {
        return false;
    }

    if (!all_dirs.empty()) {
        std::unordered_set<std::string> non_empty_dirs;
        non_empty_dirs.reserve(all_dirs.size());
        for (const auto& f : out.files) {
            InsertAncestorDirs(f.rel_path, non_empty_dirs);
        }
        for (const auto& d : all_dirs) {
            InsertAncestorDirs(d, non_empty_dirs);
        }
        for (auto& d : all_dirs) {
            if (!non_empty_dirs.contains(d)) {
                if (out.empty_dirs.size() >= MaxSnapshotEmptyDirs) {
                    return false;
                }
                out.empty_dirs.push_back(std::move(d));
            }
        }
        std::ranges::sort(out.empty_dirs);
        const auto dup = std::ranges::unique(out.empty_dirs);
        out.empty_dirs.erase(dup.begin(), dup.end());
    }

    RunLiveReadHookForTest();
    return true;
}

bool FinalizeLiveCapture(RawLiveCapture&& raw, FinalizedLiveTree& out, bool retain_bytes,
                         std::stop_token stop_token = {}) {
    out = {};
    if (!raw.valid_dir) {
        return false;
    }
    std::ranges::sort(raw.files, [](const RawCapturedFile& a, const RawCapturedFile& b) {
        return a.rel_path < b.rel_path;
    });

    out.total_bytes = raw.total_bytes;
    out.empty_dirs = std::move(raw.empty_dirs);
    out.entries.reserve(raw.files.size());
    if (retain_bytes) {
        out.files.reserve(raw.files.size());
    }

    for (auto& raw_file : raw.files) {
        if (stop_token.stop_requested()) {
            return false;
        }
        const std::string hash = Sha256Hex(raw_file.bytes);
        if (hash.empty()) {
            return false;
        }
        FileEntry entry{
            .rel_path = std::move(raw_file.rel_path),
            .size = static_cast<u64>(raw_file.bytes.size()),
            .hash = hash,
        };
        out.entries.push_back(entry);
        if (retain_bytes) {
            out.files.push_back(FinalizedCapturedFile{
                .entry = std::move(entry),
                .bytes = std::move(raw_file.bytes),
            });
        } else {
            std::vector<u8>().swap(raw_file.bytes);
        }
    }

    out.tree_hash = ComputeTreeHash(out.entries, out.empty_dirs);
    return !out.tree_hash.empty();
}

nlohmann::json SerializeManifest(const SnapshotMetadata& meta) {
    nlohmann::json files_json = nlohmann::json::array();
    for (const auto& f : meta.files) {
        files_json.push_back(nlohmann::json{
            {"rel_path", f.rel_path},
            {"size", f.size},
            {"hash", f.hash},
        });
    }
    nlohmann::json manifest{
        {"id", meta.id},
        {"timestamp_ms", meta.timestamp_ms},
        {"trigger", TriggerToString(meta.trigger)},
        {"pinned", meta.pinned},
        {"label", meta.label},
        {"total_bytes", meta.total_bytes},
        {"file_count", meta.file_count},
        {"tree_hash", meta.tree_hash},
        {"files", std::move(files_json)},
    };
    if (!meta.empty_dirs.empty()) {
        manifest["empty_dirs"] = meta.empty_dirs;
    }
    return manifest;
}

std::optional<SnapshotMetadata> ParseManifestFile(const fs::path& path) {
    std::vector<u8> raw;
    if (!ReadFileBytes(path, raw, EffectiveMaxManifestFileBytes())) {
        return std::nullopt;
    }
    const auto json = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
    if (!json.is_object()) {
        return std::nullopt;
    }
    if (!json.contains("id") || !json["id"].is_string() ||
        !json.contains("timestamp_ms") || !json["timestamp_ms"].is_number_unsigned() ||
        !json.contains("trigger") || !json["trigger"].is_string() ||
        !json.contains("pinned") || !json["pinned"].is_boolean() ||
        !json.contains("label") || !json["label"].is_string() ||
        !json.contains("total_bytes") || !json["total_bytes"].is_number_unsigned() ||
        !json.contains("file_count") || !json["file_count"].is_number_unsigned() ||
        !json.contains("tree_hash") || !json["tree_hash"].is_string() ||
        !json.contains("files") || !json["files"].is_array()) {
        return std::nullopt;
    }
    const auto trigger = TriggerFromString(json["trigger"].get<std::string>());
    if (!trigger.has_value()) {
        return std::nullopt;
    }

    SnapshotMetadata meta;
    meta.id = json["id"].get<std::string>();
    if (!IsValidSnapshotId(meta.id)) {
        return std::nullopt;
    }
    meta.timestamp_ms = json["timestamp_ms"].get<u64>();
    meta.trigger = *trigger;
    meta.pinned = json["pinned"].get<bool>();
    meta.label = json["label"].get<std::string>();
    meta.total_bytes = json["total_bytes"].get<u64>();
    meta.file_count = json["file_count"].get<u64>();
    meta.tree_hash = json["tree_hash"].get<std::string>();

    if (!IsValidBlobHash(meta.tree_hash) || meta.total_bytes > MaxSnapshotTotalBytes) {
        return std::nullopt;
    }

    const auto& files_arr = json["files"];
    if (files_arr.size() > MaxSnapshotFiles || meta.file_count != files_arr.size()) {
        return std::nullopt;
    }

    const u64 max_file_bytes = EffectiveMaxSnapshotFileBytes();
    meta.files.reserve(files_arr.size());
    std::unordered_set<std::string> seen_paths;
    seen_paths.reserve(files_arr.size());
    u64 sum_bytes = 0;
    for (const auto& item : files_arr) {
        if (!item.is_object() || !item.contains("rel_path") || !item["rel_path"].is_string() ||
            !item.contains("size") || !item["size"].is_number_unsigned() ||
            !item.contains("hash") || !item["hash"].is_string()) {
            return std::nullopt;
        }
        FileEntry entry{
            .rel_path = item["rel_path"].get<std::string>(),
            .size = item["size"].get<u64>(),
            .hash = item["hash"].get<std::string>(),
        };
        if (!IsSafeRelativePath(entry.rel_path) || !IsValidBlobHash(entry.hash) ||
            entry.size > max_file_bytes || entry.size > MaxSnapshotTotalBytes - sum_bytes) {
            return std::nullopt;
        }
        if (!seen_paths.insert(entry.rel_path).second) {
            return std::nullopt;
        }
        sum_bytes += entry.size;
        meta.files.push_back(std::move(entry));
    }
    if (sum_bytes != meta.total_bytes || meta.file_count != meta.files.size()) {
        return std::nullopt;
    }

    if (json.contains("empty_dirs")) {
        const auto& dirs_arr = json["empty_dirs"];
        if (!dirs_arr.is_array() || dirs_arr.size() > MaxSnapshotEmptyDirs) {
            return std::nullopt;
        }
        meta.empty_dirs.reserve(dirs_arr.size());
        std::unordered_set<std::string> seen_dirs;
        seen_dirs.reserve(dirs_arr.size());
        for (const auto& dir_item : dirs_arr) {
            if (!dir_item.is_string()) {
                return std::nullopt;
            }
            std::string dir_rel = dir_item.get<std::string>();
            if (!IsSafeRelativePath(dir_rel) || seen_paths.contains(dir_rel) ||
                !seen_dirs.insert(dir_rel).second) {
                return std::nullopt;
            }
            meta.empty_dirs.push_back(std::move(dir_rel));
        }
        std::ranges::sort(meta.empty_dirs);
    }

    if (ComputeTreeHash(meta.files, meta.empty_dirs) != meta.tree_hash) {
        return std::nullopt;
    }
    return meta;
}

fs::path BlobsDir(const fs::path& scope_dir) {
    return scope_dir / "blobs";
}

fs::path ManifestsDir(const fs::path& scope_dir) {
    return scope_dir / "manifests";
}

fs::path BlobPath(const fs::path& scope_dir, std::string_view hash) {
    return BlobsDir(scope_dir) / Common::FS::ToU8String(fmt::format("{}.zst", hash));
}

fs::path ManifestPath(const fs::path& scope_dir, std::string_view snapshot_id) {
    return ManifestsDir(scope_dir) / Common::FS::ToU8String(fmt::format("{}.json", snapshot_id));
}

void CollectOrphanBlobs(const fs::path& scope_dir,
                        const std::vector<SnapshotMetadata>& remaining_snapshots) {
    std::unordered_set<std::string> referenced;
    for (const auto& snap : remaining_snapshots) {
        for (const auto& f : snap.files) {
            referenced.insert(f.hash);
        }
    }
    const fs::path blobs_dir = BlobsDir(scope_dir);
    std::error_code check_ec;
    if (!fs::exists(blobs_dir, check_ec) || check_ec || !fs::is_directory(blobs_dir, check_ec) ||
        check_ec) {
        return;
    }
    std::error_code iter_ec;
    for (fs::directory_iterator it(blobs_dir, iter_ec), end; it != end && !iter_ec;
         it.increment(iter_ec)) {
        std::error_code type_ec;
        if (!it->is_regular_file(type_ec) || type_ec) {
            continue;
        }
        const fs::path p = it->path();
        if (p.extension() != ".zst") {
            continue;
        }
        const std::string stem = Common::FS::PathToUTF8String(p.stem());
        if (!referenced.contains(stem)) {
            std::error_code rm_ec;
            fs::remove(p, rm_ec);
        }
    }
}

struct ScopeMutexRegistry {
    std::mutex mutex;
    std::map<std::string, std::weak_ptr<std::mutex>> scope_mutexes;
};

std::shared_ptr<ScopeMutexRegistry> GetScopeMutexRegistry() {
    static std::shared_ptr<ScopeMutexRegistry> registry = std::make_shared<ScopeMutexRegistry>();
    return registry;
}

std::shared_ptr<std::mutex> GetScopeMutexFromRegistry(ScopeMutexRegistry& registry,
                                                      const fs::path& scope_dir) {
    const std::string key = CanonicalPathKey(scope_dir);
    std::scoped_lock lk{registry.mutex};
    std::erase_if(registry.scope_mutexes, [](const auto& kv) { return kv.second.expired(); });
    auto& weak = registry.scope_mutexes[key];
    auto sp = weak.lock();
    if (!sp) {
        sp = std::make_shared<std::mutex>();
        weak = sp;
    }
    return sp;
}

std::shared_ptr<std::mutex> GetScopeMutex(const fs::path& scope_dir) {
    return GetScopeMutexFromRegistry(*GetScopeMutexRegistry(), scope_dir);
}

struct WriteEpochRegistry {
    std::mutex mutex;
    std::map<std::string, std::weak_ptr<WriteEpoch>> epochs;
};

std::shared_ptr<WriteEpochRegistry> GetWriteEpochRegistry() {
    static std::shared_ptr<WriteEpochRegistry> registry = std::make_shared<WriteEpochRegistry>();
    return registry;
}

std::shared_ptr<WriteEpoch> GetWriteEpochFromRegistry(WriteEpochRegistry& registry,
                                                      const fs::path& live_save_dir) {
    if (live_save_dir.empty()) {
        return nullptr;
    }
    const std::string key = CanonicalPathKey(live_save_dir);
    if (key.empty()) {
        return nullptr;
    }
    std::scoped_lock lk{registry.mutex};
    std::erase_if(registry.epochs, [](const auto& kv) { return kv.second.expired(); });
    auto& weak = registry.epochs[key];
    auto sp = weak.lock();
    if (!sp) {
        sp = std::make_shared<WriteEpoch>();
        weak = sp;
    }
    return sp;
}

std::optional<std::vector<u8>> ReadAndVerifyBlob(const fs::path& blob_path, u64 expected_size,
                                                 std::string_view expected_hash,
                                                 std::string& error_out,
                                                 std::string_view rel_path) {
    const u64 max_raw_bytes = EffectiveMaxSnapshotFileBytes();
    if (expected_size > max_raw_bytes ||
        expected_size > static_cast<u64>((std::numeric_limits<std::size_t>::max)())) {
        error_out = fmt::format("Oversized blob entry for {}.", rel_path);
        return std::nullopt;
    }
    const u64 max_compressed_bytes = MaxCompressedBlobBytesForRawCap(max_raw_bytes);
    std::vector<u8> compressed;
    if (!ReadFileBytes(blob_path, compressed, max_compressed_bytes)) {
        error_out = fmt::format("Missing compressed blob for {}.", rel_path);
        return std::nullopt;
    }
    auto decompressed = Common::Compression::TryDecompressDataZSTD(
        compressed, static_cast<std::size_t>(expected_size));
    if (!decompressed.has_value() || decompressed->size() != expected_size) {
        error_out = fmt::format("Failed to decompress blob for {}.", rel_path);
        return std::nullopt;
    }
    if (Sha256Hex(*decompressed) != expected_hash) {
        error_out = fmt::format("Corrupt blob checksum for {}.", rel_path);
        return std::nullopt;
    }
    return decompressed;
}

bool VerifyBlob(const fs::path& blob_path, u64 expected_size, std::string_view expected_hash) {
    std::string ignored_error;
    return ReadAndVerifyBlob(blob_path, expected_size, expected_hash, ignored_error, {}).has_value();
}

bool SnapshotBlobsUsable(const fs::path& scope_dir, const SnapshotMetadata& meta) {
    std::unordered_set<std::string_view> verified;
    verified.reserve(meta.files.size());
    for (const auto& entry : meta.files) {
        if (!IsSafeRelativePath(entry.rel_path) || !IsValidBlobHash(entry.hash)) {
            return false;
        }
        if (!verified.insert(entry.hash).second) {
            continue;
        }
        if (!VerifyBlob(BlobPath(scope_dir, entry.hash), entry.size, entry.hash)) {
            return false;
        }
    }
    for (const auto& dir_rel : meta.empty_dirs) {
        if (!IsSafeRelativePath(dir_rel)) {
            return false;
        }
    }
    return true;
}

struct SnapshotInventory {
    std::vector<SnapshotMetadata> snapshots;
    bool complete = false;
};

SnapshotInventory LoadSnapshotInventoryLocked(const fs::path& scope_dir) {
    SnapshotInventory inv;
    try {
        const fs::path manifests_dir = ManifestsDir(scope_dir);
        std::error_code ec;
        const bool exists = fs::exists(manifests_dir, ec);
        if (ec) {
            return inv;
        }
        if (!exists) {
            inv.complete = true;
            return inv;
        }
        const bool is_dir = fs::is_directory(manifests_dir, ec);
        if (ec || !is_dir) {
            return inv;
        }

        bool all_ok = true;
        for (fs::directory_iterator it(manifests_dir, ec), end; it != end && !ec;
             it.increment(ec)) {
            std::error_code entry_ec;
            const bool is_file = it->is_regular_file(entry_ec);
            if (entry_ec) {
                all_ok = false;
                continue;
            }
            if (!is_file || it->path().extension() != ".json") {
                continue;
            }
            const std::string stem = Common::FS::PathToUTF8String(it->path().stem());
            if (auto meta = ParseManifestFile(it->path())) {
                if (meta->id != stem) {
                    LOG_WARNING(Common_Filesystem,
                                "SaveVault manifest {} has mismatched id '{}'; treating inventory "
                                "as incomplete",
                                Common::FS::PathToUTF8String(it->path()), meta->id);
                    all_ok = false;
                    continue;
                }
                inv.snapshots.push_back(std::move(*meta));
            } else {
                all_ok = false;
            }
        }
        if (ec) {
            all_ok = false;
        }

        std::ranges::sort(inv.snapshots, [](const SnapshotMetadata& a, const SnapshotMetadata& b) {
            if (a.timestamp_ms != b.timestamp_ms) {
                return a.timestamp_ms > b.timestamp_ms;
            }
            return a.id > b.id;
        });
        inv.complete = all_ok;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::LoadSnapshotInventoryLocked failed: {}", e.what());
        inv.complete = false;
    } catch (...) {
        LOG_ERROR(Common_Filesystem,
                  "SaveVault::LoadSnapshotInventoryLocked failed with unknown exception");
        inv.complete = false;
    }
    return inv;
}

bool PruneSnapshotsLocked(const fs::path& scope_dir, std::size_t max_unpinned,
                          std::optional<u64> now_ms_override,
                          std::string_view protected_snapshot_id = {},
                          std::string_view preferred_keep_id = {}) {
    auto inv = LoadSnapshotInventoryLocked(scope_dir);
    if (!inv.complete) {
        return false;
    }
    auto& snapshots = inv.snapshots;
    if (snapshots.empty()) {
        CollectOrphanBlobs(scope_dir, snapshots);
        return true;
    }

    const u64 now_ms = now_ms_override ? *now_ms_override : CurrentEpochMs();
    u64 max_ts = now_ms;
    for (const auto& snap : snapshots) {
        max_ts = std::max(max_ts, snap.timestamp_ms);
    }

    std::vector<std::size_t> unpinned_indices;
    std::optional<std::size_t> preferred_idx;
    for (std::size_t i = 0; i < snapshots.size(); ++i) {
        if (!snapshots[i].pinned) {
            unpinned_indices.push_back(i);
            if (!preferred_keep_id.empty() && snapshots[i].id == preferred_keep_id) {
                preferred_idx = i;
            }
        }
    }

    std::set<std::size_t> keep_unpinned;
    // Keep the 5 newest unpinned unconditionally (subject to max_unpinned cap).
    const std::size_t immediate_keep =
        std::min({KeepNewestUnpinned, max_unpinned, unpinned_indices.size()});
    for (std::size_t k = 0; k < immediate_keep; ++k) {
        keep_unpinned.insert(unpinned_indices[k]);
    }

    // Staggered retention: oldest-per-hour within 24h, oldest-per-day within 7d, oldest-per-week
    // > 7d. Because unpinned_indices is sorted newest-first, later items in each bucket are
    // older, so overwriting the bucket map entry yields the oldest unpinned snapshot in that
    // bucket.
    enum class Tier : u8 { Hour, Day, Week };
    std::map<std::pair<Tier, u64>, std::size_t> bucket_oldest;
    for (const std::size_t idx : unpinned_indices) {
        const u64 ts = snapshots[idx].timestamp_ms;
        const u64 age_ms = max_ts >= ts ? (max_ts - ts) : 0;
        if (age_ms <= DayMs) {
            bucket_oldest[{Tier::Hour, ts / HourMs}] = idx;
        } else if (age_ms <= WeekMs) {
            bucket_oldest[{Tier::Day, ts / DayMs}] = idx;
        } else {
            bucket_oldest[{Tier::Week, ts / WeekMs}] = idx;
        }
    }

    for (const auto& [bucket, idx] : bucket_oldest) {
        (void)bucket;
        keep_unpinned.insert(idx);
    }

    if (max_unpinned > 0 && preferred_idx.has_value()) {
        keep_unpinned.insert(*preferred_idx);
    }

    // Enforce max_unpinned by preserving newest entries (plus any newly created preferred_idx) in
    // keep_unpinned.
    if (keep_unpinned.size() > max_unpinned) {
        std::set<std::size_t> capped;
        if (max_unpinned > 0 && preferred_idx.has_value()) {
            capped.insert(*preferred_idx);
        }
        for (const std::size_t idx : keep_unpinned) {
            if (capped.size() >= max_unpinned) {
                break;
            }
            capped.insert(idx);
        }
        keep_unpinned = std::move(capped);
    }

    std::vector<SnapshotMetadata> remaining;
    remaining.reserve(snapshots.size());
    bool all_removed = true;
    for (std::size_t i = 0; i < snapshots.size(); ++i) {
        const bool is_protected =
            !protected_snapshot_id.empty() && snapshots[i].id == protected_snapshot_id;
        if (snapshots[i].pinned || keep_unpinned.contains(i) || is_protected) {
            remaining.push_back(snapshots[i]);
        } else {
            std::error_code ec;
            const fs::path manifest_path = ManifestPath(scope_dir, snapshots[i].id);
            const bool removed = fs::remove(manifest_path, ec);
            if (ec || (!removed && fs::exists(manifest_path, ec))) {
                all_removed = false;
                remaining.push_back(snapshots[i]);
            }
        }
    }

    CollectOrphanBlobs(scope_dir, remaining);
    return all_removed;
}

bool PreserveExcludedEntries(const fs::path& src_root, const fs::path& recovery_dir,
                             bool& any_preserved) {
    any_preserved = false;
    std::error_code check_ec;
    const bool exists = fs::exists(src_root, check_ec);
    if (check_ec) {
        return false;
    }
    if (!exists) {
        return true;
    }
    const bool is_dir = fs::is_directory(src_root, check_ec);
    if (check_ec || !is_dir) {
        return false;
    }
    std::error_code iter_ec;
    for (fs::recursive_directory_iterator it(src_root, iter_ec), end; it != end && !iter_ec;
         it.increment(iter_ec)) {
        const fs::path rel = it->path().lexically_relative(src_root);
        if (rel.empty()) {
            continue;
        }
        const std::string top_utf8 = Common::FS::PathToUTF8String(*rel.begin());
        if (top_utf8.starts_with(".vault_restore_")) {
            std::error_code dir_ec;
            if (it->is_directory(dir_ec)) {
                it.disable_recursion_pending();
            }
            if (dir_ec) {
                return false;
            }
            continue;
        }
        std::error_code type_ec;
        const fs::file_status st = it->symlink_status(type_ec);
        if (type_ec) {
            return false;
        }
        const bool is_sym = fs::is_symlink(st);
        const std::string rel_utf8 = Common::FS::ToUTF8String(rel.generic_u8string());
        // Root .yuzu_save_size is preserved directly into the restored save directory.
        if (!is_sym && fs::is_regular_file(st) && rel_utf8 == SaveSizeMetadataFileName) {
            continue;
        }
        const bool skipped = ShouldSkipSaveEntry(rel);
        if (is_sym || skipped) {
            if (is_sym || fs::is_directory(st)) {
                it.disable_recursion_pending();
            }
            const fs::path dest = recovery_dir / rel;
            if (!EnsureDirectoriesSynced(dest.parent_path())) {
                return false;
            }
            std::error_code op_ec;
            std::error_code rm_probe_ec;
            if (fs::symlink_status(dest, rm_probe_ec).type() != fs::file_type::not_found) {
                fs::remove_all(dest, op_ec);
                if (op_ec) {
                    return false;
                }
            }
            fs::copy(it->path(), dest,
                     fs::copy_options::recursive | fs::copy_options::copy_symlinks, op_ec);
            if (op_ec) {
                return false;
            }
            any_preserved = true;
        }
    }
    if (iter_ec) {
        return false;
    }
    if (any_preserved && !SyncDirectoryTree(recovery_dir)) {
        return false;
    }
    return true;
}

bool PreserveQuotaMetadataFile(const fs::path& target_live_dir, const fs::path& staging_dir,
                               u64 min_normal_bytes) {
    const fs::path src_quota = target_live_dir / SaveSizeMetadataFileName;
    std::error_code st_ec;
    const fs::file_status st = fs::symlink_status(src_quota, st_ec);
    if (st.type() == fs::file_type::not_found) {
        return true;
    }
    if (st_ec) {
        return false;
    }
    if (fs::is_symlink(st) || !fs::is_regular_file(st)) {
        return true;
    }
    std::vector<u8> quota_bytes;
    if (!ReadFileBytes(src_quota, quota_bytes, 65536)) {
        return false;
    }
    if (quota_bytes.size() == 8 || quota_bytes.size() == 16) {
        u64 normal_quota = 0;
        for (int i = 0; i < 8; ++i) {
            normal_quota |= static_cast<u64>(quota_bytes[static_cast<std::size_t>(i)]) << (i * 8);
        }
        if (normal_quota < min_normal_bytes) {
            for (int i = 0; i < 8; ++i) {
                quota_bytes[static_cast<std::size_t>(i)] =
                    static_cast<u8>((min_normal_bytes >> (i * 8)) & 0xFFU);
            }
        }
    }
    return WriteBytesAtomic(staging_dir / SaveSizeMetadataFileName, quota_bytes);
}

void CleanSiblingSaveJournal(const fs::path& target_live_dir,
                             const std::function<void(std::string_view)>& append_warning) {
    const std::string leaf = Common::FS::PathToUTF8String(target_live_dir.filename());
    if (leaf.empty() || leaf == "." || leaf == "..") {
        return;
    }
    const fs::path journal_dir = target_live_dir.parent_path() / ".lichii_save_journal";
    std::error_code exists_ec;
    if (!fs::exists(journal_dir, exists_ec) || exists_ec) {
        return;
    }
    std::error_code dir_ec;
    if (!fs::is_directory(journal_dir, dir_ec) || dir_ec) {
        return;
    }
    static constexpr std::array<std::string_view, 5> kExactSuffixes{
        ".committing",
        ".prev",
        ".work",
        ".stage_tmp",
        ".prev_sync_pending",
    };
    const std::string stage_tmp_prefix = fmt::format("{}.stage_tmp.", leaf);

    bool removed_any = false;
    std::error_code iter_ec;
    for (fs::directory_iterator it(journal_dir, iter_ec), end; it != end && !iter_ec;
         it.increment(iter_ec)) {
        const std::string name = Common::FS::PathToUTF8String(it->path().filename());
        bool should_remove = name.starts_with(stage_tmp_prefix);
        if (!should_remove) {
            for (const std::string_view suffix : kExactSuffixes) {
                if (name.size() == leaf.size() + suffix.size() && name.starts_with(leaf) &&
                    std::string_view{name}.substr(leaf.size()) == suffix) {
                    should_remove = true;
                    break;
                }
            }
        }
        if (should_remove) {
            std::error_code rm_ec;
            fs::remove_all(it->path(), rm_ec);
            if (rm_ec) {
                const std::string warn = fmt::format(
                    "Could not remove stale save journal entry {}: {}", name, rm_ec.message());
                append_warning(warn);
                LOG_WARNING(Common_Filesystem, "SaveVault::RestoreSnapshot: {}", warn);
            } else {
                removed_any = true;
            }
        }
    }
    if (removed_any && !SyncDirectoryPath(journal_dir)) {
        const std::string warn = "Could not persist save journal directory cleanup.";
        append_warning(warn);
        LOG_WARNING(Common_Filesystem, "SaveVault::RestoreSnapshot: {}", warn);
    }
}

std::string MakeUniqueSnapshotId(const fs::path& manifests_dir, u64 timestamp_ms,
                                 std::string_view tree_hash) {
    const std::string ts = FormatTimestampUtc(timestamp_ms);
    const std::string base_hex = tree_hash.size() >= 8 ? std::string(tree_hash.substr(0, 8))
                                                       : std::string("00000000");
    std::string candidate = fmt::format("{}_{}", ts, base_hex);
    std::error_code ec;
    if (!fs::exists(manifests_dir / Common::FS::ToU8String(candidate + ".json"), ec)) {
        return candidate;
    }
    for (u32 attempt = 0; attempt < 1024; ++attempt) {
        const u32 mixed = static_cast<u32>(NextNonce() & 0xFFFFFFFFU);
        candidate = fmt::format("{}_{:08x}", ts, mixed);
        if (!fs::exists(manifests_dir / Common::FS::ToU8String(candidate + ".json"), ec)) {
            return candidate;
        }
    }
    return fmt::format("{}_{:08x}", ts, static_cast<u32>(NextNonce() & 0xFFFFFFFFU));
}

std::optional<SnapshotMetadata> WriteSnapshotFromFinalizedLocked(
    const fs::path& scope_dir, FinalizedLiveTree&& finalized, Trigger trigger,
    std::string_view label, u64 now_ms, const SnapshotOptions& options, bool run_prune,
    std::stop_token stop_token = {}) {
    const fs::path blobs_dir = BlobsDir(scope_dir);
    const fs::path manifests_dir = ManifestsDir(scope_dir);
    if (!EnsureDirectoriesSynced(blobs_dir) || !EnsureDirectoriesSynced(manifests_dir)) {
        return std::nullopt;
    }

    const u64 max_raw_bytes = EffectiveMaxSnapshotFileBytes();
    const u64 max_compressed_bytes = MaxCompressedBlobBytesForRawCap(max_raw_bytes);
    std::unordered_set<std::string> written_this_pass;
    for (auto& file : finalized.files) {
        if (stop_token.stop_requested()) {
            return std::nullopt;
        }
        if (file.entry.size > max_raw_bytes) {
            return std::nullopt;
        }
        if (written_this_pass.contains(file.entry.hash)) {
            std::vector<u8>().swap(file.bytes);
            continue;
        }
        const fs::path dest_blob = BlobPath(scope_dir, file.entry.hash);
        std::error_code exists_ec;
        const bool blob_exists = fs::exists(dest_blob, exists_ec);
        if (exists_ec) {
            return std::nullopt;
        }
        if (blob_exists && VerifyBlob(dest_blob, file.entry.size, file.entry.hash)) {
            written_this_pass.insert(file.entry.hash);
            std::vector<u8>().swap(file.bytes);
            continue;
        }
        const u8 dummy = 0;
        const u8* src_ptr = file.bytes.empty() ? &dummy : file.bytes.data();
        const std::vector<u8> compressed =
            Common::Compression::CompressDataZSTDDefault(src_ptr, file.bytes.size());
        std::vector<u8>().swap(file.bytes);
        if (compressed.empty() || compressed.size() > max_compressed_bytes) {
            return std::nullopt;
        }
        if (!WriteBytesAtomic(dest_blob, compressed)) {
            return std::nullopt;
        }
        written_this_pass.insert(file.entry.hash);
    }

    RunPreVerifyHookForTest();
    if (stop_token.stop_requested()) {
        return std::nullopt;
    }

    SnapshotMetadata meta;
    meta.id = MakeUniqueSnapshotId(manifests_dir, now_ms, finalized.tree_hash);
    meta.timestamp_ms = now_ms;
    meta.trigger = trigger;
    meta.pinned = false;
    meta.label = std::string(label);
    meta.total_bytes = finalized.total_bytes;
    meta.file_count = static_cast<u64>(finalized.entries.size());
    meta.tree_hash = std::move(finalized.tree_hash);
    meta.files = std::move(finalized.entries);
    meta.empty_dirs = std::move(finalized.empty_dirs);

    const std::string payload =
        SerializeManifest(meta).dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    const u64 max_manifest_bytes = EffectiveMaxManifestFileBytes();
    if (payload.size() > max_manifest_bytes) {
        LOG_ERROR(Common_Filesystem,
                  "SaveVault::WriteSnapshotFromFinalizedLocked serialized manifest ({} bytes) "
                  "exceeds limit ({} bytes)",
                  payload.size(), max_manifest_bytes);
        return std::nullopt;
    }
    if (!WriteStringAtomic(ManifestPath(scope_dir, meta.id), payload)) {
        return std::nullopt;
    }

    if (run_prune) {
        (void)PruneSnapshotsLocked(scope_dir, options.max_unpinned, now_ms, {}, meta.id);
    }
    return meta;
}

std::optional<SnapshotMetadata> CreateSnapshotLocked(
    const fs::path& scope_dir, const fs::path& live_save_dir, Trigger trigger,
    std::string_view label, const SnapshotOptions& options, bool run_prune,
    std::stop_token stop_token = {}, WriteEpochRegistry* write_epoch_registry = nullptr) {
    const u64 now_ms = options.now_ms_override ? *options.now_ms_override : CurrentEpochMs();
    if (run_prune && options.max_unpinned == 0) {
        (void)PruneSnapshotsLocked(scope_dir, 0, now_ms);
        return std::nullopt;
    }

    const auto existing = LoadSnapshotInventoryLocked(scope_dir).snapshots;

    if (trigger == Trigger::AutoCommit && !existing.empty()) {
        for (const auto& snap : existing) {
            if (snap.trigger == Trigger::AutoCommit) {
                if (now_ms >= snap.timestamp_ms &&
                    (now_ms - snap.timestamp_ms) < options.min_auto_interval_ms) {
                    return std::nullopt;
                }
                break;
            }
        }
    }

    const auto write_epoch = write_epoch_registry != nullptr
                                 ? GetWriteEpochFromRegistry(*write_epoch_registry, live_save_dir)
                                 : GetWriteEpoch(live_save_dir);
    if (write_epoch != nullptr &&
        write_epoch->writer_thread.load(std::memory_order_acquire) ==
            std::this_thread::get_id()) {
        return std::nullopt;
    }

    RawLiveCapture raw_capture;
    {
        std::shared_lock<std::shared_mutex> live_lk;
        if (write_epoch != nullptr) {
            live_lk = std::shared_lock<std::shared_mutex>{write_epoch->live_mutex};
        }
        if (write_epoch != nullptr &&
            write_epoch->active_writes.load(std::memory_order_acquire) != 0) {
            return std::nullopt;
        }
        if (!CaptureLiveSaveDirLocked(live_save_dir, raw_capture, stop_token)) {
            return std::nullopt;
        }
    }

    FinalizedLiveTree finalized;
    if (!FinalizeLiveCapture(std::move(raw_capture), finalized, true, stop_token)) {
        return std::nullopt;
    }
    if (trigger == Trigger::AutoCommit && finalized.entries.empty() &&
        finalized.empty_dirs.empty()) {
        return std::nullopt;
    }
    if (trigger == Trigger::AutoCommit && !existing.empty() &&
        existing.front().tree_hash == finalized.tree_hash &&
        SnapshotBlobsUsable(scope_dir, existing.front())) {
        return std::nullopt;
    }

    return WriteSnapshotFromFinalizedLocked(scope_dir, std::move(finalized), trigger, label,
                                            now_ms, options, run_prune, std::move(stop_token));
}

std::optional<SnapshotMetadata> CreateSnapshotInternal(
    const fs::path& vault_root, u64 title_id, std::string_view scope_id,
    const fs::path& live_save_dir, Trigger trigger, std::string_view label,
    const SnapshotOptions& options, std::stop_token stop_token,
    ScopeMutexRegistry* scope_mutex_registry = nullptr,
    WriteEpochRegistry* write_epoch_registry = nullptr) {
    try {
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return std::nullopt;
        }
        const auto scope_mutex = scope_mutex_registry != nullptr
                                     ? GetScopeMutexFromRegistry(*scope_mutex_registry, scope_dir)
                                     : GetScopeMutex(scope_dir);
        std::scoped_lock scope_lk{*scope_mutex};
        return CreateSnapshotLocked(scope_dir, live_save_dir, trigger, label, options, true,
                                    std::move(stop_token), write_epoch_registry);
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::CreateSnapshot failed: {}", e.what());
        return std::nullopt;
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::CreateSnapshot failed with unknown exception");
        return std::nullopt;
    }
}

} // namespace

std::shared_ptr<WriteEpoch> GetWriteEpoch(const fs::path& live_save_dir) {
    return GetWriteEpochFromRegistry(*GetWriteEpochRegistry(), live_save_dir);
}

fs::path DefaultVaultRoot() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save_vault";
}

u64 ResolveVaultTitleIdFromSaveDir(const fs::path& live_save_dir, u64 fallback_title_id) {
    if (live_save_dir.empty()) {
        return fallback_title_id;
    }
    const fs::path trimmed = Common::FS::RemoveTrailingSeparators(live_save_dir);
    const std::string leaf = Common::FS::PathToUTF8String(trimmed.filename());
    if (const auto parsed_leaf = TryParseHexTitleId16(leaf); parsed_leaf.has_value()) {
        return *parsed_leaf;
    }
    if (leaf == "0" && trimmed.has_parent_path()) {
        const std::string parent_leaf =
            Common::FS::PathToUTF8String(trimmed.parent_path().filename());
        if (const auto parsed_parent = TryParseHexTitleId16(parent_leaf);
            parsed_parent.has_value()) {
            return *parsed_parent;
        }
    }
    return fallback_title_id;
}

fs::path ScopeDir(const fs::path& vault_root, u64 title_id, std::string_view scope_id) {
    if (vault_root.empty() || !IsValidScopeId(scope_id)) {
        return {};
    }
    return vault_root / Common::FS::ToU8String(fmt::format("{:016X}", title_id)) /
           Common::FS::ToU8String(scope_id);
}

std::optional<SnapshotMetadata> CreateSnapshot(const fs::path& vault_root, u64 title_id,
                                               std::string_view scope_id,
                                               const fs::path& live_save_dir, Trigger trigger,
                                               std::string_view label,
                                               const SnapshotOptions& options) {
    return CreateSnapshotInternal(vault_root, title_id, scope_id, live_save_dir, trigger, label,
                                  options, {});
}

namespace {

struct PendingSnapshotTask {
    fs::path vault_root;
    u64 title_id{};
    std::string scope_id;
    fs::path live_save_dir;
    SnapshotOptions options{};
};

using PendingSnapshotKey = std::tuple<std::string, u64, std::string>;

std::atomic<bool> g_worker_state_destroyed{false};

struct SnapshotWorkerState {
    std::shared_ptr<ScopeMutexRegistry> scope_mutex_registry{GetScopeMutexRegistry()};
    std::shared_ptr<WriteEpochRegistry> write_epoch_registry{GetWriteEpochRegistry()};
    std::mutex mutex;
    std::condition_variable_any cv;
    std::condition_variable done_cv;
    std::deque<PendingSnapshotKey> queue;
    std::map<PendingSnapshotKey, PendingSnapshotTask> tasks;
    bool active = false;
    bool paused_for_test = false;
    std::jthread worker;

    ~SnapshotWorkerState() {
        g_worker_state_destroyed.store(true, std::memory_order_release);
        {
            std::scoped_lock lk{mutex};
            queue.clear();
            tasks.clear();
        }
        if (worker.joinable()) {
            worker.request_stop();
            cv.notify_all();
            worker.join();
        }
    }

    void EnsureStartedLocked() {
        if (worker.joinable()) {
            return;
        }
        worker = std::jthread([this](std::stop_token st) { Run(st); });
    }

    void Run(std::stop_token st) {
        while (true) {
            std::optional<PendingSnapshotTask> task;
            {
                std::unique_lock lk{mutex};
                cv.wait(lk, st, [&] {
                    return (!paused_for_test && !queue.empty()) || st.stop_requested();
                });
                if (st.stop_requested()) {
                    return;
                }
                const auto key = std::move(queue.front());
                queue.pop_front();
                if (const auto it = tasks.find(key); it != tasks.end()) {
                    task = std::move(it->second);
                    tasks.erase(it);
                }
                active = task.has_value();
            }

            if (task.has_value()) {
                try {
                    (void)CreateSnapshotInternal(task->vault_root, task->title_id, task->scope_id,
                                                 task->live_save_dir, Trigger::AutoCommit, {},
                                                 task->options, st, scope_mutex_registry.get(),
                                                 write_epoch_registry.get());
                } catch (const std::exception& e) {
                    LOG_ERROR(Common_Filesystem, "SaveVault async snapshot failed: {}", e.what());
                } catch (...) {
                    LOG_ERROR(Common_Filesystem,
                              "SaveVault async snapshot failed with unknown exception");
                }
                {
                    std::scoped_lock lk{mutex};
                    active = false;
                }
            }
            done_cv.notify_all();
        }
    }
};

SnapshotWorkerState& GetSnapshotWorkerState() {
    // Construct registries before worker state so static teardown joins the worker first.
    (void)GetScopeMutexRegistry();
    (void)GetWriteEpochRegistry();
    static SnapshotWorkerState state;
    return state;
}

} // namespace

void EnqueueAutoSnapshot(const fs::path& vault_root, u64 title_id, std::string_view scope_id,
                         const fs::path& live_save_dir, const SnapshotOptions& options) {
    if (vault_root.empty() || live_save_dir.empty() || !IsValidScopeId(scope_id) ||
        g_worker_state_destroyed.load(std::memory_order_acquire)) {
        return;
    }
    auto& state = GetSnapshotWorkerState();
    PendingSnapshotKey key{CanonicalPathKey(vault_root), title_id, std::string{scope_id}};
    PendingSnapshotTask task{
        .vault_root = vault_root,
        .title_id = title_id,
        .scope_id = std::string{scope_id},
        .live_save_dir = live_save_dir,
        .options = options,
    };
    {
        std::scoped_lock lk{state.mutex};
        state.EnsureStartedLocked();
        if (const auto it = state.tasks.find(key); it != state.tasks.end()) {
            it->second = std::move(task);
        } else {
            auto [ins_it, inserted] = state.tasks.emplace(key, std::move(task));
            (void)inserted;
            try {
                state.queue.push_back(std::move(key));
            } catch (...) {
                state.tasks.erase(ins_it);
                throw;
            }
        }
    }
    state.cv.notify_one();
}

bool WaitForPendingSnapshots(std::optional<std::chrono::milliseconds> timeout) {
    if (g_worker_state_destroyed.load(std::memory_order_acquire)) {
        return true;
    }
    auto& state = GetSnapshotWorkerState();
    std::unique_lock lk{state.mutex};
    const auto done = [&] { return state.queue.empty() && !state.active; };
    if (!timeout.has_value()) {
        state.done_cv.wait(lk, done);
        return true;
    }
    return state.done_cv.wait_for(lk, *timeout, done);
}

namespace Detail {

void SetWorkerPausedForTest(bool paused) {
    if (g_worker_state_destroyed.load(std::memory_order_acquire)) {
        return;
    }
    auto& state = GetSnapshotWorkerState();
    {
        std::scoped_lock lk{state.mutex};
        state.EnsureStartedLocked();
        state.paused_for_test = paused;
    }
    if (!paused) {
        state.cv.notify_all();
    }
}

void SetLiveReadHookForTest(std::function<void()> hook) {
    std::scoped_lock lk{g_test_hooks_mutex};
    g_live_read_hook_for_test = std::move(hook);
}

void SetPreVerifyHookForTest(std::function<void()> hook) {
    std::scoped_lock lk{g_test_hooks_mutex};
    g_pre_verify_hook_for_test = std::move(hook);
}

void SetPostSwapHookForTest(std::function<void()> hook) {
    std::scoped_lock lk{g_test_hooks_mutex};
    g_post_swap_hook_for_test = std::move(hook);
}

void SetSyncDirectoryHookForTest(std::function<bool(const fs::path&)> hook) {
    std::scoped_lock lk{g_test_hooks_mutex};
    g_sync_directory_hook_for_test = std::move(hook);
}

void SetMaxSnapshotFileBytesForTest(std::optional<u64> max_bytes) {
    std::scoped_lock lk{g_test_hooks_mutex};
    g_max_snapshot_file_bytes_for_test = max_bytes;
}

void SetMaxManifestFileBytesForTest(std::optional<u64> max_bytes) {
    std::scoped_lock lk{g_test_hooks_mutex};
    g_max_manifest_file_bytes_for_test = max_bytes;
}

u64 MaxCompressedBlobBytesForTest(u64 max_raw_bytes) {
    return MaxCompressedBlobBytesForRawCap(max_raw_bytes);
}

u64 ZstdCompressBoundForTest(u64 max_raw_bytes) {
    return static_cast<u64>(ZSTD_compressBound(static_cast<std::size_t>(max_raw_bytes)));
}

} // namespace Detail

std::vector<SnapshotMetadata> ListSnapshots(const fs::path& vault_root, u64 title_id,
                                            std::string_view scope_id) {
    try {
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return {};
        }
        const auto scope_mutex = GetScopeMutex(scope_dir);
        std::scoped_lock scope_lk{*scope_mutex};
        return LoadSnapshotInventoryLocked(scope_dir).snapshots;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::ListSnapshots failed: {}", e.what());
        return {};
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::ListSnapshots failed with unknown exception");
        return {};
    }
}

bool PruneSnapshots(const fs::path& vault_root, u64 title_id, std::string_view scope_id,
                    std::size_t max_unpinned, std::optional<u64> now_ms_override) {
    try {
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return false;
        }
        const auto scope_mutex = GetScopeMutex(scope_dir);
        std::scoped_lock scope_lk{*scope_mutex};
        return PruneSnapshotsLocked(scope_dir, max_unpinned, now_ms_override);
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::PruneSnapshots failed: {}", e.what());
        return false;
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::PruneSnapshots failed with unknown exception");
        return false;
    }
}

bool SetSnapshotPinnedAndLabel(const fs::path& vault_root, u64 title_id, std::string_view scope_id,
                               std::string_view snapshot_id, bool pinned, std::string_view label) {
    try {
        if (!IsValidSnapshotId(snapshot_id)) {
            return false;
        }
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return false;
        }
        const auto scope_mutex = GetScopeMutex(scope_dir);
        std::scoped_lock scope_lk{*scope_mutex};
        const fs::path manifest_path = ManifestPath(scope_dir, snapshot_id);
        auto meta = ParseManifestFile(manifest_path);
        if (!meta.has_value() || meta->id != snapshot_id) {
            return false;
        }
        meta->pinned = pinned;
        meta->label = std::string(label);
        const std::string payload =
            SerializeManifest(*meta).dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
        const u64 max_manifest_bytes = EffectiveMaxManifestFileBytes();
        if (payload.size() > max_manifest_bytes) {
            LOG_ERROR(Common_Filesystem,
                      "SaveVault::SetSnapshotPinnedAndLabel serialized manifest ({} bytes) "
                      "exceeds limit ({} bytes)",
                      payload.size(), max_manifest_bytes);
            return false;
        }
        return WriteStringAtomic(manifest_path, payload);
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::SetSnapshotPinnedAndLabel failed: {}", e.what());
        return false;
    } catch (...) {
        LOG_ERROR(Common_Filesystem,
                  "SaveVault::SetSnapshotPinnedAndLabel failed with unknown exception");
        return false;
    }
}

bool DeleteSnapshot(const fs::path& vault_root, u64 title_id, std::string_view scope_id,
                    std::string_view snapshot_id) {
    try {
        if (!IsValidSnapshotId(snapshot_id)) {
            return false;
        }
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return false;
        }
        const auto scope_mutex = GetScopeMutex(scope_dir);
        std::scoped_lock scope_lk{*scope_mutex};
        const fs::path manifest_path = ManifestPath(scope_dir, snapshot_id);
        std::error_code ec;
        if (!fs::exists(manifest_path, ec) || ec) {
            return false;
        }
        if (!fs::remove(manifest_path, ec) || ec) {
            return false;
        }
        const auto inv = LoadSnapshotInventoryLocked(scope_dir);
        if (inv.complete) {
            CollectOrphanBlobs(scope_dir, inv.snapshots);
        }
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::DeleteSnapshot failed: {}", e.what());
        return false;
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::DeleteSnapshot failed with unknown exception");
        return false;
    }
}

std::optional<LiveSaveSummary> CaptureLiveSaveSummary(const fs::path& live_save_dir) {
    try {
        if (live_save_dir.empty()) {
            return std::nullopt;
        }
        const auto write_epoch = GetWriteEpoch(live_save_dir);
        if (write_epoch != nullptr &&
            write_epoch->writer_thread.load(std::memory_order_acquire) ==
                std::this_thread::get_id()) {
            return std::nullopt;
        }

        RawLiveCapture raw_live;
        bool live_exists = false;
        {
            std::shared_lock<std::shared_mutex> live_lk;
            if (write_epoch != nullptr) {
                live_lk = std::shared_lock<std::shared_mutex>{write_epoch->live_mutex};
            }
            if (write_epoch != nullptr &&
                write_epoch->active_writes.load(std::memory_order_acquire) != 0) {
                return std::nullopt;
            }
            std::error_code ec;
            live_exists = fs::exists(live_save_dir, ec);
            if (ec) {
                return std::nullopt;
            }
            if (live_exists) {
                const bool live_is_dir = fs::is_directory(live_save_dir, ec);
                if (ec || !live_is_dir || !CaptureLiveSaveDirLocked(live_save_dir, raw_live)) {
                    return std::nullopt;
                }
            }
        }

        LiveSaveSummary summary;
        if (!live_exists) {
            summary.exists = false;
            summary.tree_hash = ComputeTreeHash({});
            return summary;
        }

        FinalizedLiveTree finalized;
        if (!FinalizeLiveCapture(std::move(raw_live), finalized, false)) {
            return std::nullopt;
        }
        summary.exists = true;
        summary.file_count = static_cast<u64>(finalized.entries.size());
        summary.empty_dir_count = static_cast<u64>(finalized.empty_dirs.size());
        summary.total_bytes = finalized.total_bytes;
        summary.tree_hash = std::move(finalized.tree_hash);
        summary.files = std::move(finalized.entries);
        summary.empty_dirs = std::move(finalized.empty_dirs);
        return summary;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::CaptureLiveSaveSummary failed: {}", e.what());
        return std::nullopt;
    } catch (...) {
        LOG_ERROR(Common_Filesystem,
                  "SaveVault::CaptureLiveSaveSummary failed with unknown exception");
        return std::nullopt;
    }
}

DiffSummary DiffSnapshotAgainstLiveSummary(const SnapshotMetadata& snapshot,
                                           const LiveSaveSummary& live_summary) {
    std::unordered_map<std::string_view, const FileEntry*> snap_map;
    snap_map.reserve(snapshot.files.size());
    for (const auto& entry : snapshot.files) {
        snap_map.emplace(entry.rel_path, &entry);
    }

    DiffSummary diff;
    std::unordered_set<std::string_view> seen_in_live;
    seen_in_live.reserve(live_summary.files.size());
    for (const auto& live_entry : live_summary.files) {
        seen_in_live.insert(live_entry.rel_path);
        const auto it = snap_map.find(live_entry.rel_path);
        if (it == snap_map.end()) {
            ++diff.added;
        } else if (it->second->size != live_entry.size || it->second->hash != live_entry.hash) {
            ++diff.modified;
        }
    }
    for (const auto& snap_entry : snapshot.files) {
        if (!seen_in_live.contains(snap_entry.rel_path)) {
            ++diff.removed;
        }
    }
    constexpr u64 max_s64 = static_cast<u64>((std::numeric_limits<s64>::max)());
    if (live_summary.total_bytes >= snapshot.total_bytes) {
        const u64 delta = live_summary.total_bytes - snapshot.total_bytes;
        diff.bytes_delta_abs = delta;
        diff.bytes_delta_negative = false;
        diff.bytes_delta =
            delta <= max_s64 ? static_cast<s64>(delta) : (std::numeric_limits<s64>::max)();
    } else {
        const u64 delta = snapshot.total_bytes - live_summary.total_bytes;
        diff.bytes_delta_abs = delta;
        diff.bytes_delta_negative = true;
        diff.bytes_delta =
            delta <= max_s64 ? -static_cast<s64>(delta) : (std::numeric_limits<s64>::min)();
    }
    return diff;
}

std::unordered_map<std::string, DiffSummary> DiffSnapshotsAgainstLive(
    const fs::path& vault_root, u64 title_id, std::string_view scope_id,
    const fs::path& live_save_dir) {
    try {
        if (live_save_dir.empty()) {
            return {};
        }
        const auto snapshots = ListSnapshots(vault_root, title_id, scope_id);
        if (snapshots.empty()) {
            return {};
        }
        const auto live_summary = CaptureLiveSaveSummary(live_save_dir);
        if (!live_summary.has_value()) {
            return {};
        }
        std::unordered_map<std::string, DiffSummary> out;
        out.reserve(snapshots.size());
        for (const auto& snap : snapshots) {
            out.emplace(snap.id, DiffSnapshotAgainstLiveSummary(snap, *live_summary));
        }
        return out;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::DiffSnapshotsAgainstLive failed: {}", e.what());
        return {};
    } catch (...) {
        LOG_ERROR(Common_Filesystem,
                  "SaveVault::DiffSnapshotsAgainstLive failed with unknown exception");
        return {};
    }
}

std::optional<DiffSummary> DiffSnapshotAgainstLive(const fs::path& vault_root, u64 title_id,
                                                   std::string_view scope_id,
                                                   std::string_view snapshot_id,
                                                   const fs::path& live_save_dir) {
    try {
        if (!IsValidSnapshotId(snapshot_id) || live_save_dir.empty()) {
            return std::nullopt;
        }
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return std::nullopt;
        }
        std::optional<SnapshotMetadata> meta;
        {
            const auto scope_mutex = GetScopeMutex(scope_dir);
            std::scoped_lock scope_lk{*scope_mutex};
            meta = ParseManifestFile(ManifestPath(scope_dir, snapshot_id));
        }
        if (!meta.has_value() || meta->id != snapshot_id) {
            return std::nullopt;
        }

        const auto live_summary = CaptureLiveSaveSummary(live_save_dir);
        if (!live_summary.has_value()) {
            return std::nullopt;
        }
        return DiffSnapshotAgainstLiveSummary(*meta, *live_summary);
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::DiffSnapshotAgainstLive failed: {}", e.what());
        return std::nullopt;
    } catch (...) {
        LOG_ERROR(Common_Filesystem,
                  "SaveVault::DiffSnapshotAgainstLive failed with unknown exception");
        return std::nullopt;
    }
}

RestoreResult RestoreSnapshot(const fs::path& vault_root, u64 title_id, std::string_view scope_id,
                              std::string_view snapshot_id, const fs::path& live_save_dir,
                              const SnapshotOptions& options) {
    RestoreResult result;
    try {
        const fs::path target_live_dir = Common::FS::RemoveTrailingSeparators(live_save_dir);
        if (!IsValidSnapshotId(snapshot_id) || target_live_dir.empty() ||
            !target_live_dir.has_parent_path()) {
            result.error = "Invalid restore target or snapshot ID.";
            return result;
        }
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            result.error = "Invalid save vault scope.";
            return result;
        }
        const auto scope_mutex = GetScopeMutex(scope_dir);
        std::scoped_lock scope_lk{*scope_mutex};

        const auto target = ParseManifestFile(ManifestPath(scope_dir, snapshot_id));
        if (!target.has_value() || target->id != snapshot_id) {
            result.error = "Snapshot manifest is missing or corrupt.";
            return result;
        }

        const auto write_epoch = GetWriteEpoch(target_live_dir);
        if (write_epoch != nullptr &&
            write_epoch->writer_thread.load(std::memory_order_acquire) ==
                std::this_thread::get_id()) {
            result.error = "Live save directory has an active write in progress.";
            return result;
        }

        const u64 now_ms = options.now_ms_override ? *options.now_ms_override : CurrentEpochMs();
        const u64 nonce = NextNonce();
        const fs::path recovery_dir =
            scope_dir / "recovery" /
            Common::FS::ToU8String(fmt::format("{}_{:016x}", FormatTimestampUtc(now_ms), nonce));
        bool recovery_created = false;
        bool staging_committed = false;

        std::error_code pre_ec;
        const bool initial_live_exists = fs::exists(target_live_dir, pre_ec);
        if (pre_ec) {
            result.error = "Failed to inspect live save directory before restore.";
            return result;
        }
        if (initial_live_exists) {
            const bool initial_is_dir = fs::is_directory(target_live_dir, pre_ec);
            if (pre_ec || !initial_is_dir) {
                result.error = "Live save path is not a directory.";
                return result;
            }
        }

        const fs::path parent_dir = target_live_dir.parent_path();
        if (!EnsureDirectoriesSynced(parent_dir)) {
            result.error = "Failed to prepare save parent directory.";
            return result;
        }

        const fs::path staging_dir = parent_dir /
                                     Common::FS::ToU8String(
                                         fmt::format(".vault_restore_staging_{:016x}", nonce));
        fs::remove_all(staging_dir, pre_ec);
        pre_ec.clear();
        if (!EnsureDirectoriesSynced(staging_dir)) {
            result.error = "Failed to create restore staging directory.";
            return result;
        }
        SCOPE_EXIT {
            if (!staging_committed) {
                std::error_code cleanup_ec;
                fs::remove_all(staging_dir, cleanup_ec);
                if (recovery_created) {
                    fs::remove_all(recovery_dir, cleanup_ec);
                }
            }
        };

        for (const auto& entry : target->files) {
            if (!IsSafeRelativePath(entry.rel_path) || !IsValidBlobHash(entry.hash)) {
                result.error = "Snapshot contains an invalid file entry.";
                return result;
            }
            const fs::path blob_path = BlobPath(scope_dir, entry.hash);
            const auto decompressed =
                ReadAndVerifyBlob(blob_path, entry.size, entry.hash, result.error, entry.rel_path);
            if (!decompressed.has_value()) {
                return result;
            }

            const fs::path out_file = staging_dir / fs::path(Common::FS::ToU8String(entry.rel_path));
            if (!WriteBytesAtomic(out_file, *decompressed)) {
                result.error = fmt::format("Failed to write staged file {}.", entry.rel_path);
                return result;
            }
        }

        for (const auto& dir_rel : target->empty_dirs) {
            if (!IsSafeRelativePath(dir_rel)) {
                result.error = "Snapshot contains an invalid directory entry.";
                return result;
            }
            const fs::path out_dir = staging_dir / fs::path(Common::FS::ToU8String(dir_rel));
            if (!EnsureDirectoriesSynced(out_dir)) {
                result.error = fmt::format("Failed to create staged directory {}.", dir_rel);
                return result;
            }
        }

        auto append_warning = [&result](std::string_view msg) {
            if (result.warning.empty()) {
                result.warning = std::string(msg);
            } else {
                result.warning.push_back(' ');
                result.warning.append(msg);
            }
        };

        {
            std::unique_lock<std::shared_mutex> live_lk;
            if (write_epoch != nullptr) {
                live_lk = std::unique_lock<std::shared_mutex>{write_epoch->live_mutex};
            }

            std::error_code live_ec;
            const bool live_exists = fs::exists(target_live_dir, live_ec);
            if (live_ec) {
                result.error = "Failed to inspect live save directory before restore.";
                return result;
            }
            if (live_exists) {
                const bool live_is_dir = fs::is_directory(target_live_dir, live_ec);
                if (live_ec || !live_is_dir) {
                    result.error = "Live save path is not a directory.";
                    return result;
                }
                if (!PreserveQuotaMetadataFile(target_live_dir, staging_dir,
                                               target->total_bytes)) {
                    result.error = "Failed to preserve live save size metadata before restore.";
                    return result;
                }
                if (!PreserveExcludedEntries(target_live_dir, recovery_dir, recovery_created)) {
                    std::error_code cleanup_ec;
                    fs::remove_all(recovery_dir, cleanup_ec);
                    recovery_created = false;
                    result.error = "Failed to preserve excluded live save files before restore.";
                    return result;
                }
                RawLiveCapture raw_live;
                FinalizedLiveTree finalized_live;
                if (!CaptureLiveSaveDirLocked(target_live_dir, raw_live) ||
                    !FinalizeLiveCapture(std::move(raw_live), finalized_live, true)) {
                    result.error = "Failed to inspect live save directory before restore.";
                    return result;
                }
                if (finalized_live.tree_hash != target->tree_hash) {
                    result.pre_restore_snapshot = WriteSnapshotFromFinalizedLocked(
                        scope_dir, std::move(finalized_live), Trigger::PreRestore,
                        "Before restore", now_ms, options, false);
                    if (!result.pre_restore_snapshot.has_value()) {
                        result.error = "Failed to create PreRestore safety snapshot.";
                        return result;
                    }
                }
            }

            if (result.pre_restore_snapshot.has_value()) {
                const fs::path pre_manifest_path =
                    ManifestPath(scope_dir, result.pre_restore_snapshot->id);
                const auto verified_pre = ParseManifestFile(pre_manifest_path);
                if (!verified_pre.has_value() ||
                    verified_pre->id != result.pre_restore_snapshot->id ||
                    verified_pre->tree_hash != result.pre_restore_snapshot->tree_hash ||
                    !SnapshotBlobsUsable(scope_dir, *verified_pre) ||
                    !SyncDirectoryPath(ManifestsDir(scope_dir))) {
                    result.pre_restore_snapshot.reset();
                    result.error = "PreRestore safety snapshot could not be verified before swap.";
                    return result;
                }
            }

            if (!SyncDirectoryPath(staging_dir)) {
                result.error = "Failed to persist staged restore directory before swap.";
                return result;
            }

            std::error_code swap_ec;
            const bool swap_existing = fs::exists(target_live_dir, swap_ec);
            if (swap_ec) {
                result.error =
                    fmt::format("Failed to inspect live save directory: {}", swap_ec.message());
                return result;
            }
            if (swap_existing) {
                const fs::path prev_dir = parent_dir / Common::FS::ToU8String(fmt::format(
                                                           ".vault_restore_prev_{:016x}", nonce));
                fs::remove_all(prev_dir, swap_ec);
                swap_ec.clear();
                fs::rename(target_live_dir, prev_dir, swap_ec);
                if (swap_ec) {
                    result.error = fmt::format("Failed to move existing save directory aside: {}",
                                               swap_ec.message());
                    return result;
                }
                fs::rename(staging_dir, target_live_dir, swap_ec);
                if (swap_ec) {
                    std::error_code rollback_ec;
                    fs::rename(prev_dir, target_live_dir, rollback_ec);
                    if (rollback_ec) {
                        result.retained_previous_dir = prev_dir;
                        result.error = fmt::format(
                            "Failed to swap restored save directory into place ({}); rollback "
                            "also failed ({}). Previous save remains at: {}",
                            swap_ec.message(), rollback_ec.message(),
                            Common::FS::PathToUTF8String(prev_dir));
                    } else {
                        (void)SyncDirectoryPath(parent_dir);
                        result.error = fmt::format(
                            "Failed to swap restored save directory into place: {}",
                            swap_ec.message());
                    }
                    return result;
                }
                if (!SyncDirectoryPath(parent_dir)) {
                    std::error_code unstage_ec;
                    fs::rename(target_live_dir, staging_dir, unstage_ec);
                    if (unstage_ec) {
                        staging_committed = true;
                        result.retained_previous_dir = prev_dir;
                        result.error = fmt::format(
                            "Failed to persist save parent directory after restore; previous save "
                            "remains at: {}",
                            Common::FS::PathToUTF8String(prev_dir));
                        return result;
                    }
                    std::error_code rollback_ec;
                    fs::rename(prev_dir, target_live_dir, rollback_ec);
                    if (rollback_ec) {
                        result.retained_previous_dir = prev_dir;
                        result.error = fmt::format(
                            "Failed to persist save parent directory after restore and rollback "
                            "failed ({}). Previous save remains at: {}",
                            rollback_ec.message(), Common::FS::PathToUTF8String(prev_dir));
                        return result;
                    }
                    (void)SyncDirectoryPath(parent_dir);
                    result.error =
                        "Failed to persist save parent directory after restore; rolled back to "
                        "previous save.";
                    return result;
                }
                staging_committed = true;

                try {
                    bool post_preserved = false;
                    if (PreserveExcludedEntries(prev_dir, recovery_dir, post_preserved)) {
                        if (post_preserved) {
                            recovery_created = true;
                        }
                        std::error_code rm_prev_ec;
                        fs::remove_all(prev_dir, rm_prev_ec);
                        if (rm_prev_ec) {
                            LOG_WARNING(
                                Common_Filesystem,
                                "SaveVault::RestoreSnapshot could not remove previous save "
                                "directory {}: {}",
                                Common::FS::PathToUTF8String(prev_dir), rm_prev_ec.message());
                        }
                    } else {
                        result.retained_previous_dir = prev_dir;
                        append_warning(
                            "Excluded live save files could not be copied to recovery.");
                        LOG_WARNING(
                            Common_Filesystem,
                            "SaveVault::RestoreSnapshot left previous save directory at {} "
                            "because excluded files could not be copied to recovery",
                            Common::FS::PathToUTF8String(prev_dir));
                    }
                } catch (const std::exception& e) {
                    result.retained_previous_dir = prev_dir;
                    append_warning(
                        fmt::format("Excluded live save files recovery failed ({}).", e.what()));
                    LOG_WARNING(Common_Filesystem,
                                "SaveVault::RestoreSnapshot left previous save directory at {}: {}",
                                Common::FS::PathToUTF8String(prev_dir), e.what());
                } catch (...) {
                    result.retained_previous_dir = prev_dir;
                    append_warning("Excluded live save files recovery failed.");
                    LOG_WARNING(
                        Common_Filesystem,
                        "SaveVault::RestoreSnapshot left previous save directory at {} due to "
                        "unknown error",
                        Common::FS::PathToUTF8String(prev_dir));
                }
            } else {
                fs::rename(staging_dir, target_live_dir, swap_ec);
                if (swap_ec) {
                    result.error = fmt::format("Failed to place restored save directory: {}",
                                               swap_ec.message());
                    return result;
                }
                if (!SyncDirectoryPath(parent_dir)) {
                    std::error_code unstage_ec;
                    fs::rename(target_live_dir, staging_dir, unstage_ec);
                    if (unstage_ec) {
                        staging_committed = true;
                    }
                    result.error = "Failed to persist save parent directory after restore.";
                    return result;
                }
                staging_committed = true;
            }

            CleanSiblingSaveJournal(target_live_dir, append_warning);
        }

        if (recovery_created) {
            result.recovery_dir = recovery_dir;
        }

        try {
            RunPostSwapHookForTest();
            if (result.pre_restore_snapshot.has_value()) {
                if (!PruneSnapshotsLocked(scope_dir, options.max_unpinned, now_ms,
                                          result.pre_restore_snapshot->id)) {
                    const std::string prune_warn = "Post-restore snapshot pruning did not complete.";
                    append_warning(prune_warn);
                    LOG_WARNING(Common_Filesystem, "SaveVault::RestoreSnapshot: {}", prune_warn);
                }
            }
        } catch (const std::exception& e) {
            const std::string prune_warn =
                fmt::format("Post-restore snapshot pruning failed ({}).", e.what());
            append_warning(prune_warn);
            LOG_WARNING(Common_Filesystem, "SaveVault::RestoreSnapshot: {}", prune_warn);
        } catch (...) {
            const std::string prune_warn = "Post-restore snapshot pruning failed.";
            append_warning(prune_warn);
            LOG_WARNING(Common_Filesystem, "SaveVault::RestoreSnapshot: {}", prune_warn);
        }

        result.success = true;
        return result;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::RestoreSnapshot failed: {}", e.what());
        if (result.error.empty()) {
            result.error = e.what();
        }
        return result;
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::RestoreSnapshot failed with unknown exception");
        if (result.error.empty()) {
            result.error = "Unknown error during restore.";
        }
        return result;
    }
}

} // namespace Common::SaveVault
