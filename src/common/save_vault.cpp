// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/save_vault.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <ctime>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <set>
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

#include "common/fs/file.h"
#include "common/fs/fs_types.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/zstd_compression.h"

namespace Common::SaveVault {

namespace fs = std::filesystem;

namespace {

constexpr u64 HourMs = 3'600'000ULL;
constexpr u64 DayMs = 24ULL * HourMs;
constexpr u64 WeekMs = 7ULL * DayMs;
constexpr std::size_t KeepNewestUnpinned = 5;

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
    return EndsWithCaseInsensitive(filename, ".tmp");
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

std::string ComputeTreeHash(const std::vector<FileEntry>& files) {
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
    for (const auto& entry : files) {
        const std::string line = fmt::format("{}\0{}\0{}\n", entry.rel_path, entry.size, entry.hash);
        if (EVP_DigestUpdate(ctx, line.data(), line.size()) != 1) {
            return {};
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

bool ReadFileBytes(const fs::path& path, std::vector<u8>& out) {
    Common::FS::IOFile file(path, Common::FS::FileAccessMode::Read,
                           Common::FS::FileType::BinaryFile,
                           Common::FS::FileShareFlag::ShareReadWrite);
    if (!file.IsOpen()) {
        return false;
    }
    const u64 size = file.GetSize();
    out.resize(static_cast<std::size_t>(size));
    if (size == 0) {
        return true;
    }
    return file.ReadSpan<u8>(out) == size;
}

bool WriteBytesAtomic(const fs::path& dest_path, std::span<const u8> bytes) {
    std::error_code ec;
    fs::create_directories(dest_path.parent_path(), ec);
    if (ec) {
        return false;
    }
    const fs::path tmp_path = dest_path.parent_path() /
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
            fs::remove(tmp_path, ec);
            return false;
        }
        if (!file.Flush() || !file.Close()) {
            fs::remove(tmp_path, ec);
            return false;
        }
    }
    fs::rename(tmp_path, dest_path, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
        return false;
    }
    return true;
}

bool WriteStringAtomic(const fs::path& dest_path, std::string_view text) {
    const std::span<const u8> bytes(reinterpret_cast<const u8*>(text.data()), text.size());
    return WriteBytesAtomic(dest_path, bytes);
}

struct ScannedFile {
    FileEntry entry;
    fs::path full_path;
};

struct LiveTreeScan {
    bool valid_dir = false;
    std::vector<ScannedFile> files;
    std::vector<FileEntry> entries;
    u64 total_bytes = 0;
    std::string tree_hash;
};

bool ScanLiveSaveDir(const fs::path& live_save_dir, LiveTreeScan& out) {
    out = {};
    std::error_code ec;
    if (live_save_dir.empty() || !fs::exists(live_save_dir, ec) ||
        !fs::is_directory(live_save_dir, ec)) {
        return false;
    }
    out.valid_dir = true;

    for (fs::recursive_directory_iterator it(live_save_dir, ec), end; it != end && !ec;
         it.increment(ec)) {
        const fs::path rel = it->path().lexically_relative(live_save_dir);
        if (ShouldSkipSaveEntry(rel)) {
            if (it->is_directory(ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (it->is_symlink(ec) || !it->is_regular_file(ec)) {
            continue;
        }
        std::vector<u8> bytes;
        if (!ReadFileBytes(it->path(), bytes)) {
            return false;
        }
        const std::string hash = Sha256Hex(bytes);
        if (hash.empty()) {
            return false;
        }
        const std::string rel_utf8 = Common::FS::ToUTF8String(rel.generic_u8string());
        if (!IsSafeRelativePath(rel_utf8)) {
            return false;
        }
        const u64 file_size = static_cast<u64>(bytes.size());
        out.total_bytes += file_size;
        out.files.push_back(ScannedFile{
            .entry = FileEntry{.rel_path = rel_utf8, .size = file_size, .hash = hash},
            .full_path = it->path(),
        });
    }
    if (ec) {
        return false;
    }

    std::ranges::sort(out.files, [](const ScannedFile& a, const ScannedFile& b) {
        return a.entry.rel_path < b.entry.rel_path;
    });
    out.entries.reserve(out.files.size());
    for (const auto& f : out.files) {
        out.entries.push_back(f.entry);
    }
    out.tree_hash = ComputeTreeHash(out.entries);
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
    return nlohmann::json{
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
}

std::optional<SnapshotMetadata> ParseManifestFile(const fs::path& path) {
    std::vector<u8> raw;
    if (!ReadFileBytes(path, raw)) {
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

    meta.files.reserve(json["files"].size());
    for (const auto& item : json["files"]) {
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
        if (!IsSafeRelativePath(entry.rel_path) || !IsValidBlobHash(entry.hash)) {
            return std::nullopt;
        }
        meta.files.push_back(std::move(entry));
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
    std::error_code ec;
    if (!fs::exists(blobs_dir, ec) || !fs::is_directory(blobs_dir, ec)) {
        return;
    }
    for (fs::directory_iterator it(blobs_dir, ec), end; it != end && !ec; it.increment(ec)) {
        if (!it->is_regular_file(ec)) {
            continue;
        }
        const fs::path p = it->path();
        if (p.extension() != ".zst") {
            continue;
        }
        const std::string stem = Common::FS::PathToUTF8String(p.stem());
        if (!referenced.contains(stem)) {
            fs::remove(p, ec);
        }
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

} // namespace

fs::path DefaultVaultRoot() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save_vault";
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
    try {
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return std::nullopt;
        }

        const u64 now_ms = options.now_ms_override ? *options.now_ms_override : CurrentEpochMs();
        const auto existing = ListSnapshots(vault_root, title_id, scope_id);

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

        LiveTreeScan scan;
        if (!ScanLiveSaveDir(live_save_dir, scan)) {
            return std::nullopt;
        }
        if (trigger == Trigger::AutoCommit && scan.files.empty()) {
            return std::nullopt;
        }
        if (trigger == Trigger::AutoCommit && !existing.empty() &&
            existing.front().tree_hash == scan.tree_hash) {
            return std::nullopt;
        }

        const fs::path blobs_dir = BlobsDir(scope_dir);
        const fs::path manifests_dir = ManifestsDir(scope_dir);
        std::error_code ec;
        fs::create_directories(blobs_dir, ec);
        if (ec) {
            return std::nullopt;
        }
        fs::create_directories(manifests_dir, ec);
        if (ec) {
            return std::nullopt;
        }

        std::unordered_set<std::string> written_this_pass;
        for (const auto& file : scan.files) {
            if (written_this_pass.contains(file.entry.hash)) {
                continue;
            }
            const fs::path dest_blob = BlobPath(scope_dir, file.entry.hash);
            if (fs::exists(dest_blob, ec)) {
                written_this_pass.insert(file.entry.hash);
                continue;
            }
            std::vector<u8> raw;
            if (!ReadFileBytes(file.full_path, raw)) {
                return std::nullopt;
            }
            const u8 dummy = 0;
            const u8* src_ptr = raw.empty() ? &dummy : raw.data();
            const std::vector<u8> compressed =
                Common::Compression::CompressDataZSTDDefault(src_ptr, raw.size());
            if (compressed.empty()) {
                return std::nullopt;
            }
            if (!WriteBytesAtomic(dest_blob, compressed)) {
                return std::nullopt;
            }
            written_this_pass.insert(file.entry.hash);
        }

        SnapshotMetadata meta;
        meta.id = MakeUniqueSnapshotId(manifests_dir, now_ms, scan.tree_hash);
        meta.timestamp_ms = now_ms;
        meta.trigger = trigger;
        meta.pinned = false;
        meta.label = std::string(label);
        meta.total_bytes = scan.total_bytes;
        meta.file_count = static_cast<u64>(scan.entries.size());
        meta.tree_hash = std::move(scan.tree_hash);
        meta.files = std::move(scan.entries);

        const std::string payload =
            SerializeManifest(meta).dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
        if (!WriteStringAtomic(ManifestPath(scope_dir, meta.id), payload)) {
            return std::nullopt;
        }

        PruneSnapshots(vault_root, title_id, scope_id, options.max_unpinned, now_ms);
        return meta;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::CreateSnapshot failed: {}", e.what());
        return std::nullopt;
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::CreateSnapshot failed with unknown exception");
        return std::nullopt;
    }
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

struct SnapshotWorkerState {
    std::mutex mutex;
    std::condition_variable_any cv;
    std::condition_variable done_cv;
    std::deque<PendingSnapshotKey> queue;
    std::map<PendingSnapshotKey, PendingSnapshotTask> tasks;
    bool active = false;
    std::jthread worker;

    ~SnapshotWorkerState() {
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
                cv.wait(lk, st, [&] { return !queue.empty() || st.stop_requested(); });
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
                    (void)CreateSnapshot(task->vault_root, task->title_id, task->scope_id,
                                         task->live_save_dir, Trigger::AutoCommit, {},
                                         task->options);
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
                done_cv.notify_all();
            }
        }
    }
};

SnapshotWorkerState& GetSnapshotWorkerState() {
    static SnapshotWorkerState state;
    return state;
}

} // namespace

void EnqueueAutoSnapshot(const fs::path& vault_root, u64 title_id, std::string_view scope_id,
                         const fs::path& live_save_dir, const SnapshotOptions& options) {
    if (vault_root.empty() || live_save_dir.empty() || !IsValidScopeId(scope_id)) {
        return;
    }
    auto& state = GetSnapshotWorkerState();
    PendingSnapshotKey key{Common::FS::PathToUTF8String(vault_root), title_id,
                           std::string{scope_id}};
    {
        std::scoped_lock lk{state.mutex};
        state.EnsureStartedLocked();
        if (!state.tasks.contains(key)) {
            state.queue.push_back(key);
        }
        state.tasks.insert_or_assign(std::move(key), PendingSnapshotTask{
                                                         .vault_root = vault_root,
                                                         .title_id = title_id,
                                                         .scope_id = std::string{scope_id},
                                                         .live_save_dir = live_save_dir,
                                                         .options = options,
                                                     });
    }
    state.cv.notify_one();
}

void WaitForPendingSnapshots() {
    auto& state = GetSnapshotWorkerState();
    std::unique_lock lk{state.mutex};
    state.done_cv.wait(lk, [&] { return state.queue.empty() && !state.active; });
}

std::vector<SnapshotMetadata> ListSnapshots(const fs::path& vault_root, u64 title_id,
                                            std::string_view scope_id) {
    std::vector<SnapshotMetadata> out;
    try {
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return out;
        }
        const fs::path manifests_dir = ManifestsDir(scope_dir);
        std::error_code ec;
        if (!fs::exists(manifests_dir, ec) || !fs::is_directory(manifests_dir, ec)) {
            return out;
        }
        for (fs::directory_iterator it(manifests_dir, ec), end; it != end && !ec;
             it.increment(ec)) {
            if (!it->is_regular_file(ec)) {
                continue;
            }
            if (it->path().extension() != ".json") {
                continue;
            }
            if (auto meta = ParseManifestFile(it->path())) {
                out.push_back(std::move(*meta));
            }
        }
        std::ranges::sort(out, [](const SnapshotMetadata& a, const SnapshotMetadata& b) {
            if (a.timestamp_ms != b.timestamp_ms) {
                return a.timestamp_ms > b.timestamp_ms;
            }
            return a.id > b.id;
        });
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::ListSnapshots failed: {}", e.what());
        out.clear();
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::ListSnapshots failed with unknown exception");
        out.clear();
    }
    return out;
}

bool PruneSnapshots(const fs::path& vault_root, u64 title_id, std::string_view scope_id,
                    std::size_t max_unpinned, std::optional<u64> now_ms_override) {
    try {
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return false;
        }
        auto snapshots = ListSnapshots(vault_root, title_id, scope_id);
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
        for (std::size_t i = 0; i < snapshots.size(); ++i) {
            if (!snapshots[i].pinned) {
                unpinned_indices.push_back(i);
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

        // Enforce max_unpinned by preserving newest entries in keep_unpinned.
        if (keep_unpinned.size() > max_unpinned) {
            std::set<std::size_t> capped;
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
        std::error_code ec;
        for (std::size_t i = 0; i < snapshots.size(); ++i) {
            if (snapshots[i].pinned || keep_unpinned.contains(i)) {
                remaining.push_back(snapshots[i]);
            } else {
                fs::remove(ManifestPath(scope_dir, snapshots[i].id), ec);
            }
        }

        CollectOrphanBlobs(scope_dir, remaining);
        return true;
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
        const fs::path manifest_path = ManifestPath(scope_dir, snapshot_id);
        auto meta = ParseManifestFile(manifest_path);
        if (!meta.has_value()) {
            return false;
        }
        meta->pinned = pinned;
        meta->label = std::string(label);
        return WriteStringAtomic(
            manifest_path,
            SerializeManifest(*meta).dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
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
        const fs::path manifest_path = ManifestPath(scope_dir, snapshot_id);
        std::error_code ec;
        if (!fs::exists(manifest_path, ec)) {
            return false;
        }
        if (!fs::remove(manifest_path, ec) || ec) {
            return false;
        }
        const auto remaining = ListSnapshots(vault_root, title_id, scope_id);
        CollectOrphanBlobs(scope_dir, remaining);
        return true;
    } catch (const std::exception& e) {
        LOG_ERROR(Common_Filesystem, "SaveVault::DeleteSnapshot failed: {}", e.what());
        return false;
    } catch (...) {
        LOG_ERROR(Common_Filesystem, "SaveVault::DeleteSnapshot failed with unknown exception");
        return false;
    }
}

std::optional<DiffSummary> DiffSnapshotAgainstLive(const fs::path& vault_root, u64 title_id,
                                                   std::string_view scope_id,
                                                   std::string_view snapshot_id,
                                                   const fs::path& live_save_dir) {
    try {
        if (!IsValidSnapshotId(snapshot_id)) {
            return std::nullopt;
        }
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            return std::nullopt;
        }
        const auto meta = ParseManifestFile(ManifestPath(scope_dir, snapshot_id));
        if (!meta.has_value()) {
            return std::nullopt;
        }

        LiveTreeScan live;
        std::error_code ec;
        if (fs::exists(live_save_dir, ec) && fs::is_directory(live_save_dir, ec)) {
            if (!ScanLiveSaveDir(live_save_dir, live)) {
                return std::nullopt;
            }
        }

        std::unordered_map<std::string_view, const FileEntry*> snap_map;
        snap_map.reserve(meta->files.size());
        for (const auto& entry : meta->files) {
            snap_map.emplace(entry.rel_path, &entry);
        }

        DiffSummary diff;
        std::unordered_set<std::string_view> seen_in_live;
        seen_in_live.reserve(live.entries.size());
        for (const auto& live_entry : live.entries) {
            seen_in_live.insert(live_entry.rel_path);
            const auto it = snap_map.find(live_entry.rel_path);
            if (it == snap_map.end()) {
                ++diff.added;
            } else if (it->second->size != live_entry.size || it->second->hash != live_entry.hash) {
                ++diff.modified;
            }
        }
        for (const auto& snap_entry : meta->files) {
            if (!seen_in_live.contains(snap_entry.rel_path)) {
                ++diff.removed;
            }
        }
        diff.bytes_delta = static_cast<s64>(live.total_bytes) - static_cast<s64>(meta->total_bytes);
        return diff;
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
        if (!IsValidSnapshotId(snapshot_id) || live_save_dir.empty() ||
            !live_save_dir.has_parent_path()) {
            result.error = "Invalid restore target or snapshot ID.";
            return result;
        }
        const fs::path scope_dir = ScopeDir(vault_root, title_id, scope_id);
        if (scope_dir.empty()) {
            result.error = "Invalid save vault scope.";
            return result;
        }
        const auto target = ParseManifestFile(ManifestPath(scope_dir, snapshot_id));
        if (!target.has_value()) {
            result.error = "Snapshot manifest is missing or corrupt.";
            return result;
        }

        std::error_code ec;
        if (fs::exists(live_save_dir, ec) && fs::is_directory(live_save_dir, ec)) {
            LiveTreeScan live;
            if (!ScanLiveSaveDir(live_save_dir, live)) {
                result.error = "Failed to inspect live save directory before restore.";
                return result;
            }
            if (!live.entries.empty() && live.tree_hash != target->tree_hash) {
                result.pre_restore_snapshot =
                    CreateSnapshot(vault_root, title_id, scope_id, live_save_dir, Trigger::PreRestore,
                                   "Before restore", options);
                if (!result.pre_restore_snapshot.has_value()) {
                    result.error = "Failed to create PreRestore safety snapshot.";
                    return result;
                }
            }
        }

        const fs::path parent_dir = live_save_dir.parent_path();
        fs::create_directories(parent_dir, ec);
        if (ec) {
            result.error = "Failed to prepare save parent directory.";
            return result;
        }

        const u64 nonce = NextNonce();
        const fs::path staging_dir =
            parent_dir / Common::FS::ToU8String(fmt::format(".vault_restore_staging_{:016x}", nonce));
        fs::remove_all(staging_dir, ec);
        fs::create_directories(staging_dir, ec);
        if (ec) {
            result.error = "Failed to create restore staging directory.";
            return result;
        }
        bool staging_committed = false;
        SCOPE_EXIT {
            if (!staging_committed) {
                std::error_code cleanup_ec;
                fs::remove_all(staging_dir, cleanup_ec);
            }
        };

        for (const auto& entry : target->files) {
            if (!IsSafeRelativePath(entry.rel_path) || !IsValidBlobHash(entry.hash)) {
                result.error = "Snapshot contains an invalid file entry.";
                return result;
            }
            const fs::path blob_path = BlobPath(scope_dir, entry.hash);
            std::vector<u8> compressed;
            if (!ReadFileBytes(blob_path, compressed)) {
                result.error = fmt::format("Missing compressed blob for {}.", entry.rel_path);
                return result;
            }
            const auto decompressed = Common::Compression::TryDecompressDataZSTD(
                compressed, static_cast<std::size_t>(entry.size));
            if (!decompressed.has_value() || decompressed->size() != entry.size) {
                result.error = fmt::format("Failed to decompress blob for {}.", entry.rel_path);
                return result;
            }
            if (Sha256Hex(*decompressed) != entry.hash) {
                result.error = fmt::format("Corrupt blob checksum for {}.", entry.rel_path);
                return result;
            }

            const fs::path out_file = staging_dir / fs::path(Common::FS::ToU8String(entry.rel_path));
            if (!WriteBytesAtomic(out_file, *decompressed)) {
                result.error = fmt::format("Failed to write staged file {}.", entry.rel_path);
                return result;
            }
        }

        if (fs::exists(live_save_dir, ec)) {
            const fs::path prev_dir =
                parent_dir / Common::FS::ToU8String(fmt::format(".vault_restore_prev_{:016x}", nonce));
            fs::remove_all(prev_dir, ec);
            ec.clear();
            fs::rename(live_save_dir, prev_dir, ec);
            if (ec) {
                result.error =
                    fmt::format("Failed to move existing save directory aside: {}", ec.message());
                return result;
            }
            fs::rename(staging_dir, live_save_dir, ec);
            if (ec) {
                std::error_code rollback_ec;
                fs::rename(prev_dir, live_save_dir, rollback_ec);
                result.error = fmt::format("Failed to swap restored save directory into place: {}",
                                           ec.message());
                return result;
            }
            staging_committed = true;
            std::error_code cleanup_ec;
            fs::remove_all(prev_dir, cleanup_ec);
        } else {
            fs::rename(staging_dir, live_save_dir, ec);
            if (ec) {
                result.error = fmt::format("Failed to place restored save directory: {}", ec.message());
                return result;
            }
            staging_committed = true;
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
