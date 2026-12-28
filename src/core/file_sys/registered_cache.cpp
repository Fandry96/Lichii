// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <limits>
#include <random>
#include <regex>
#include <openssl/evp.h>
#include "common/assert.h"
#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/random.h"
#include "common/string_util.h"
#include "core/crypto/key_manager.h"
#include "core/crypto/ncz_decompressor.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/decrypted_nca.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/submission_package.h"
#include "core/file_sys/vfs/vfs_concat.h"
#include "core/loader/loader.h"

namespace FileSys {

// The size of blocks to use when vfs raw copying into nand.
constexpr size_t VFS_RC_LARGE_COPY_BLOCK = 0x400000;

std::string ContentProviderEntry::DebugInfo() const {
    return fmt::format("title_id={:016X}, content_type={:02X}", title_id, static_cast<u8>(type));
}

bool operator<(const ContentProviderEntry& lhs, const ContentProviderEntry& rhs) {
    return (lhs.title_id < rhs.title_id) || (lhs.title_id == rhs.title_id && lhs.type < rhs.type);
}

bool operator==(const ContentProviderEntry& lhs, const ContentProviderEntry& rhs) {
    return std::tie(lhs.title_id, lhs.type) == std::tie(rhs.title_id, rhs.type);
}

bool operator!=(const ContentProviderEntry& lhs, const ContentProviderEntry& rhs) {
    return !operator==(lhs, rhs);
}

static bool FollowsTwoDigitDirFormat(std::string_view name) {
    static const std::regex two_digit_regex("000000[0-9A-F]{2}", std::regex_constants::ECMAScript |
                                                                     std::regex_constants::icase);
    return std::regex_match(name.begin(), name.end(), two_digit_regex);
}

static bool FollowsNcaIdFormat(std::string_view name) {
    static const std::regex nca_id_regex("[0-9A-F]{32}\\.nca", std::regex_constants::ECMAScript |
                                                                   std::regex_constants::icase);
    static const std::regex nca_id_cnmt_regex(
        "[0-9A-F]{32}\\.cnmt.nca", std::regex_constants::ECMAScript | std::regex_constants::icase);
    return (name.size() == 36 && std::regex_match(name.begin(), name.end(), nca_id_regex)) ||
           (name.size() == 41 && std::regex_match(name.begin(), name.end(), nca_id_cnmt_regex));
}

static std::string GetRelativePathFromNcaID(const std::array<u8, 16>& nca_id, bool second_hex_upper,
                                            bool within_two_digit, bool cnmt_suffix) {
    const auto nca_str = Common::HexToString(nca_id, second_hex_upper);

    if (!within_two_digit) {
        const auto format_str = fmt::runtime(cnmt_suffix ? "/{}.cnmt.nca" : "/{}.nca");
        return fmt::format(format_str, nca_str);
    }

    Core::Crypto::SHA256Hash hash{};
    u32 hash_len = 0;
    EVP_Digest(nca_id.data(), nca_id.size(), hash.data(), &hash_len, EVP_sha256(), nullptr);

    const auto format_str =
        fmt::runtime(cnmt_suffix ? "/000000{:02X}/{}.cnmt.nca" : "/000000{:02X}/{}.nca");

    LOG_DEBUG(Loader, "Decoded {} bytes, nca id {}", hash_len, nca_str);

    return fmt::format(format_str, hash[0], nca_str);
}

static std::array<std::string, 5> GetNcaRelativePaths(const NcaID& nca_id) {
    return {
        GetRelativePathFromNcaID(nca_id, true, true, false),
        GetRelativePathFromNcaID(nca_id, true, false, false),
        GetRelativePathFromNcaID(nca_id, false, true, false),
        GetRelativePathFromNcaID(nca_id, false, false, false),
        GetRelativePathFromNcaID(nca_id, false, false, true),
    };
}

struct ExistingNca {
    std::string path;
    bool is_directory = false;
};

static std::optional<ExistingNca> FindExistingNcaAt(const VirtualDir& dir,
                                                    const std::string& path) {
    if (dir->GetFileRelative(path) != nullptr) {
        return ExistingNca{path, false};
    }
    if (dir->GetDirectoryRelative(path) != nullptr) {
        return ExistingNca{path, true};
    }
    return std::nullopt;
}

static std::optional<ExistingNca> FindExistingNca(const VirtualDir& dir, const NcaID& id) {
    for (const auto& path : GetNcaRelativePaths(id)) {
        if (auto existing = FindExistingNcaAt(dir, path)) {
            return existing;
        }
    }
    return std::nullopt;
}

static bool DeleteExistingNca(const VirtualDir& dir, const ExistingNca& existing) {
    const auto name = Common::FS::GetFilename(existing.path);
    if (existing.is_directory) {
        const auto entry = dir->GetDirectoryRelative(existing.path);
        const auto parent = entry != nullptr ? entry->GetParentDirectory() : nullptr;
        return parent != nullptr && parent->DeleteSubdirectoryRecursive(name);
    }
    const auto entry = dir->GetFileRelative(existing.path);
    const auto parent = entry != nullptr ? entry->GetContainingDirectory() : nullptr;
    return parent != nullptr && parent->DeleteFile(name);
}

static bool DeleteAllExistingNcas(const VirtualDir& dir, const NcaID& id, bool* found = nullptr) {
    bool any = false;
    bool removed = true;
    for (const auto& path : GetNcaRelativePaths(id)) {
        const auto existing = FindExistingNcaAt(dir, path);
        if (!existing) {
            continue;
        }
        any = true;
        removed &= DeleteExistingNca(dir, *existing);
    }
    if (found != nullptr) {
        *found = any;
    }
    return any && removed;
}

static bool DeleteNcaTemporaryEntries(const VirtualDir& dir, const NcaID& id) {
    bool removed = true;
    for (const auto& path : GetNcaRelativePaths(id)) {
        for (const auto suffix : {".bak", ".tmp"}) {
            const auto temp_path = path + suffix;
            const auto name = Common::FS::GetFilename(temp_path);
            if (const auto file = dir->GetFileRelative(temp_path)) {
                const auto parent = file->GetContainingDirectory();
                removed &= parent != nullptr && parent->DeleteFile(name);
            } else if (const auto directory = dir->GetDirectoryRelative(temp_path)) {
                const auto parent = directory->GetParentDirectory();
                removed &= parent != nullptr && parent->DeleteSubdirectoryRecursive(name);
            }
        }
    }
    return removed;
}

static std::string GetCNMTName(TitleType type, u64 title_id) {
    static constexpr std::array<const char*, 9> TITLE_TYPE_NAMES{
        "SystemProgram",
        "SystemData",
        "SystemUpdate",
        "BootImagePackage",
        "BootImagePackageSafe",
        "Application",
        "Patch",
        "AddOnContent",
        "" ///< Currently unknown 'DeltaTitle'
    };

    auto index = static_cast<std::size_t>(type);
    // If the index is after the jump in TitleType, subtract it out.
    if (index >= static_cast<std::size_t>(TitleType::Application)) {
        index -= static_cast<std::size_t>(TitleType::Application) -
                 static_cast<std::size_t>(TitleType::FirmwarePackageB);
    }
    return fmt::format("{}_{:016x}.cnmt", TITLE_TYPE_NAMES[index], title_id);
}

static std::shared_ptr<NSP> OpenExternalContainer(const VirtualFile& file, Loader::FileType type) {
    if (!file) {
        return nullptr;
    }

    if (type == Loader::FileType::Unknown || type == Loader::FileType::Error) {
        type = Loader::IdentifyFile(file);
        if (type == Loader::FileType::Unknown) {
            type = Loader::GuessFromFilename(file->GetName());
        }
    }

    if (type == Loader::FileType::NSP) {
        auto nsp = std::make_shared<NSP>(file);
        return nsp->GetStatus() == Loader::ResultStatus::Success ? nsp : nullptr;
    }

    if (type == Loader::FileType::XCI) {
        XCI xci(file);
        if (xci.GetStatus() != Loader::ResultStatus::Success) {
            return nullptr;
        }

        auto secure_partition = xci.GetSecurePartitionNSP();
        if (secure_partition == nullptr) {
            return nullptr;
        }

        return secure_partition;
    }

    // SAF-backed files can occasionally fail type-guessing despite being valid NSP/XCI.
    // As a last resort, probe both container parsers directly.
    {
        auto nsp = std::make_shared<NSP>(file);
        if (nsp->GetStatus() == Loader::ResultStatus::Success) {
            return nsp;
        }
    }
    {
        XCI xci(file);
        if (xci.GetStatus() == Loader::ResultStatus::Success) {
            auto secure_partition = xci.GetSecurePartitionNSP();
            if (secure_partition != nullptr) {
                return secure_partition;
            }
        }
    }

    return nullptr;
}

template <typename Callback>
bool ForEachContainerEntry(const std::shared_ptr<NSP>& nsp, bool only_content,
                           std::optional<u64> base_program_id, Callback&& on_entry) {
    if (!nsp) {
        return false;
    }

    const auto& ncas = nsp->GetNCAs();
    if (ncas.empty()) {
        return false;
    }

    std::map<u64, u32> versions;
    std::map<u64, std::string> version_strings;

    for (const auto& [title_id, nca_map] : ncas) {
        for (const auto& [type_pair, nca] : nca_map) {
            if (!nca) {
                continue;
            }

            const auto& [title_type, content_type] = type_pair;

            if (content_type == ContentRecordType::Meta) {
                const auto subdirs = nca->GetSubdirectories();
                if (!subdirs.empty()) {
                    for (const auto& inner_file : subdirs[0]->GetFiles()) {
                        if (inner_file->GetExtension() == "cnmt") {
                            const CNMT cnmt(inner_file);
                            versions[cnmt.GetTitleID()] = cnmt.GetTitleVersion();
                            break;
                        }
                    }
                }
            }

            if (title_type == TitleType::Update && content_type == ContentRecordType::Control) {
                const auto romfs = nca->GetRomFS();
                if (!romfs) {
                    continue;
                }

                const auto extracted = ExtractRomFS(romfs);
                if (!extracted) {
                    continue;
                }

                auto nacp_file = extracted->GetFile("control.nacp");
                if (!nacp_file) {
                    nacp_file = extracted->GetFile("Control.nacp");
                }
                if (!nacp_file) {
                    continue;
                }

                const NACP nacp(nacp_file);
                auto version_string = nacp.GetVersionString();
                if (!version_string.empty()) {
                    version_strings[title_id] = std::move(version_string);
                }
            }
        }
    }

    bool added_entries = false;
    for (const auto& [title_id, nca_map] : ncas) {
        const bool own_title = !base_program_id || GetBaseTitleID(title_id) == *base_program_id;

        for (const auto& [type_pair, nca] : nca_map) {
            const auto& [title_type, content_type] = type_pair;
            if (!own_title &&
                (title_type != TitleType::AOC || !IsAddOnOf(title_id, *base_program_id))) {
                continue;
            }
            if (only_content && title_type != TitleType::Update && title_type != TitleType::AOC) {
                continue;
            }

            auto entry_file = nca ? nca->GetBaseFile() : nullptr;
            if (!entry_file) {
                continue;
            }

            u32 version = 0;
            std::string version_string;

            if (title_type == TitleType::Update) {
                const auto shared_id = GetUpdateTitleID(GetBaseTitleID(title_id));
                auto version_it = versions.find(title_id);
                if (version_it == versions.end()) {
                    version_it = versions.find(shared_id);
                }
                if (version_it != versions.end()) {
                    version = version_it->second;
                }

                auto version_str_it = version_strings.find(title_id);
                if (version_str_it == version_strings.end()) {
                    version_str_it = version_strings.find(shared_id);
                }
                if (version_str_it != version_strings.end()) {
                    version_string = version_str_it->second;
                }
            }

            on_entry(title_type, content_type, title_id, entry_file, version, version_string);
            added_entries = true;
        }
    }

    return added_entries;
}

static void UpsertExternalVersionEntry(std::vector<ExternalUpdateEntry>& multi_version_entries,
                                       u64 title_id, u32 version,
                                       const std::string& version_string,
                                       ContentRecordType content_type, const VirtualFile& file) {
    auto it = std::find_if(multi_version_entries.begin(), multi_version_entries.end(),
                           [title_id, version](const ExternalUpdateEntry& entry) {
                               return entry.title_id == title_id && entry.version == version;
                           });

    if (it == multi_version_entries.end()) {
        ExternalUpdateEntry update_entry;
        update_entry.title_id = title_id;
        update_entry.version = version;
        update_entry.version_string = version_string;
        update_entry.files[static_cast<std::size_t>(content_type)] = file;
        multi_version_entries.push_back(std::move(update_entry));
        return;
    }

    it->files[static_cast<std::size_t>(content_type)] = file;
    if (it->version_string.empty() && !version_string.empty()) {
        it->version_string = version_string;
    }
}

template <typename EntryMap, typename VersionMap>
static bool AddExternalEntriesFromContainer(const std::shared_ptr<NSP>& nsp, EntryMap& entries,
                                            VersionMap& versions,
                                            std::vector<ExternalUpdateEntry>& multi_version_entries) {
    return ForEachContainerEntry(
        nsp, true, std::nullopt,
        [&entries, &versions,
         &multi_version_entries](TitleType title_type, ContentRecordType content_type, u64 title_id,
                                 const VirtualFile& file, u32 version,
                                 const std::string& version_string) {
            entries[{title_id, content_type, title_type}] = file;

            if (title_type == TitleType::Update) {
                versions[title_id] = version;
                UpsertExternalVersionEntry(multi_version_entries, title_id, version, version_string,
                                           content_type, file);
            }
        });
}

ContentRecordType GetCRTypeFromNCAType(NCAContentType type) {
    switch (type) {
    case NCAContentType::Program:
        // TODO(DarkLordZach): Differentiate between Program and Patch
        return ContentRecordType::Program;
    case NCAContentType::Meta:
        return ContentRecordType::Meta;
    case NCAContentType::Control:
        return ContentRecordType::Control;
    case NCAContentType::Data:
    case NCAContentType::PublicData:
        return ContentRecordType::Data;
    case NCAContentType::Manual:
        // TODO(DarkLordZach): Peek at NCA contents to differentiate Manual and Legal.
        return ContentRecordType::HtmlDocument;
    default:
        ASSERT_MSG(false, "Invalid NCAContentType={:02X}", type);
        return ContentRecordType{};
    }
}

ContentProvider::~ContentProvider() = default;

bool ContentProvider::HasEntry(ContentProviderEntry entry) const {
    return HasEntry(entry.title_id, entry.type);
}

VirtualFile ContentProvider::GetEntryUnparsed(ContentProviderEntry entry) const {
    return GetEntryUnparsed(entry.title_id, entry.type);
}

VirtualFile ContentProvider::GetEntryRaw(ContentProviderEntry entry) const {
    return GetEntryRaw(entry.title_id, entry.type);
}

std::unique_ptr<NCA> ContentProvider::GetEntry(ContentProviderEntry entry) const {
    return GetEntry(entry.title_id, entry.type);
}

std::vector<ContentProviderEntry> ContentProvider::ListEntries() const {
    return ListEntriesFilter(std::nullopt, std::nullopt, std::nullopt);
}

std::optional<u64> ContentProvider::GetParentApplicationId(u64 program_id) const {
    const auto application_id = GetBaseTitleID(program_id);
    const auto program_index = program_id - application_id;
    if (program_index == 0 || program_index > std::numeric_limits<u8>::max()) {
        return std::nullopt;
    }
    if (!ListEntriesFilter(TitleType::Application, ContentRecordType::Meta, program_id).empty()) {
        return std::nullopt;
    }
    if ((!ListEntriesFilter(TitleType::Application, ContentRecordType::Meta, application_id).empty() && HasEntry(program_id, ContentRecordType::Program))
     || (!ListEntriesFilter(TitleType::Update, ContentRecordType::Meta, GetUpdateTitleID(application_id)).empty() && HasEntry(GetUpdateTitleID(program_id), ContentRecordType::Program))) {
        return application_id;
    }
    return std::nullopt;
}

PlaceholderCache::PlaceholderCache(VirtualDir dir_) : dir(std::move(dir_)) {}

bool PlaceholderCache::Create(const NcaID& id, u64 size) const {
    const auto path = GetRelativePathFromNcaID(id, false, true, false);

    if (dir->GetFileRelative(path) != nullptr) {
        return false;
    }

    Core::Crypto::SHA256Hash hash{};
    u32 hash_len = 0;
    EVP_Digest(id.data(), id.size(), hash.data(), &hash_len, EVP_sha256(), nullptr);

    LOG_DEBUG(Loader, "Decoded {} bytes, nca id {}", hash_len, id);

    const auto dirname = fmt::format("000000{:02X}", hash[0]);

    const auto dir2 = GetOrCreateDirectoryRelative(dir, dirname);

    if (dir2 == nullptr)
        return false;

    const auto file = dir2->CreateFile(fmt::format("{}.nca", Common::HexToString(id, false)));

    if (file == nullptr)
        return false;

    return file->Resize(size);
}

bool PlaceholderCache::Prepare(const NcaID& id, u64 size) const {
    if (!Exists(id))
        return Create(id, size);

    return Size(id) >= size || SetSize(id, size);
}

bool PlaceholderCache::Delete(const NcaID& id) const {
    const auto path = GetRelativePathFromNcaID(id, false, true, false);

    if (dir->GetFileRelative(path) == nullptr) {
        return false;
    }

    Core::Crypto::SHA256Hash hash{};
    u32 hash_len = 0;
    EVP_Digest(id.data(), id.size(), hash.data(), &hash_len, EVP_sha256(), nullptr);

    LOG_DEBUG(Loader, "Decoded {} bytes, nca id {}", hash_len, id);

    const auto dirname = fmt::format("000000{:02X}", hash[0]);

    const auto dir2 = GetOrCreateDirectoryRelative(dir, dirname);

    const auto res = dir2->DeleteFile(fmt::format("{}.nca", Common::HexToString(id, false)));

    return res;
}

bool PlaceholderCache::Exists(const NcaID& id) const {
    const auto path = GetRelativePathFromNcaID(id, false, true, false);

    return dir->GetFileRelative(path) != nullptr;
}

bool PlaceholderCache::Write(const NcaID& id, u64 offset, const std::vector<u8>& data) const {
    const auto path = GetRelativePathFromNcaID(id, false, true, false);
    const auto file = dir->GetFileRelative(path);

    if (file == nullptr)
        return false;

    // A placeholder is as large as it was created or resized to, and a write stays inside it. A
    // guest offset must not grow the backing file on its own.
    const u64 size = file->GetSize();
    if (offset > size || data.size() > size - offset)
        return false;

    return file->WriteBytes(data, offset) == data.size();
}

bool PlaceholderCache::Register(RegisteredCache* cache, const NcaID& placeholder,
                                const NcaID& install) const {
    const auto path = GetRelativePathFromNcaID(placeholder, false, true, false);
    const auto file = dir->GetFileRelative(path);

    if (file == nullptr)
        return false;

    const auto res = cache->RawInstallNCA(NCA{file}, &VfsRawCopy, false, install);

    if (res != InstallResult::Success)
        return false;

    return Delete(placeholder);
}

bool PlaceholderCache::CleanAll() const {
    return dir->GetParentDirectory()->CleanSubdirectoryRecursive(dir->GetName());
}

std::optional<std::array<u8, 0x10>> PlaceholderCache::GetRightsID(const NcaID& id) const {
    const auto path = GetRelativePathFromNcaID(id, false, true, false);
    const auto file = dir->GetFileRelative(path);

    if (file == nullptr)
        return std::nullopt;

    NCA nca{file};

    if (nca.GetStatus() != Loader::ResultStatus::Success &&
        nca.GetStatus() != Loader::ResultStatus::ErrorMissingBKTRBaseRomFS) {
        return std::nullopt;
    }

    const auto rights_id = nca.GetRightsId();
    if (rights_id == NcaID{})
        return std::nullopt;

    return rights_id;
}

u64 PlaceholderCache::Size(const NcaID& id) const {
    const auto path = GetRelativePathFromNcaID(id, false, true, false);
    const auto file = dir->GetFileRelative(path);

    if (file == nullptr)
        return 0;

    return file->GetSize();
}

bool PlaceholderCache::SetSize(const NcaID& id, u64 new_size) const {
    const auto path = GetRelativePathFromNcaID(id, false, true, false);
    const auto file = dir->GetFileRelative(path);

    if (file == nullptr)
        return false;

    return file->Resize(new_size);
}

std::vector<NcaID> PlaceholderCache::List() const {
    std::vector<NcaID> out;
    for (const auto& sdir : dir->GetSubdirectories()) {
        for (const auto& file : sdir->GetFiles()) {
            const auto name = file->GetName();
            if (name.length() == 36 && name.ends_with(".nca")) {
                out.push_back(Common::HexStringToArray<0x10>(name.substr(0, 32)));
            }
        }
    }
    return out;
}

NcaID PlaceholderCache::Generate() {
    auto gen = Common::Random::GetMT19937();
    std::uniform_int_distribution<u64> distribution(1, (std::numeric_limits<u64>::max)());
    NcaID out{};
    const auto v1 = distribution(gen);
    const auto v2 = distribution(gen);
    std::memcpy(out.data(), &v1, sizeof(u64));
    std::memcpy(out.data() + sizeof(u64), &v2, sizeof(u64));
    return out;
}

VirtualFile RegisteredCache::OpenFileOrDirectoryConcat(const VirtualDir& open_dir,
                                                       std::string_view path) const {
    if (open_dir == nullptr) {
        return nullptr;
    }
    const auto file = open_dir->GetFileRelative(path);
    if (file != nullptr) {
        return file;
    }

    const auto nca_dir = open_dir->GetDirectoryRelative(path);
    if (nca_dir == nullptr) {
        return nullptr;
    }

    const auto files = nca_dir->GetFiles();
    if (files.size() == 1 && files[0]->GetName() == "00") {
        return files[0];
    }

    std::vector<VirtualFile> concat;
    // Since the files are a two-digit hex number, max is FF.
    for (std::size_t i = 0; i < 0x100; ++i) {
        auto next = nca_dir->GetFile(fmt::format("{:02X}", i));
        if (next != nullptr) {
            concat.push_back(std::move(next));
        } else {
            next = nca_dir->GetFile(fmt::format("{:02x}", i));
            if (next != nullptr) {
                concat.push_back(std::move(next));
            } else {
                break;
            }
        }
    }

    if (concat.empty()) {
        return nullptr;
    }

    auto name = concat.front()->GetName();
    return ConcatenatedVfsFile::MakeConcatenatedFile(std::move(name), std::move(concat));
}

VirtualFile RegisteredCache::GetFileAtID(NcaID id) const {
    // Try all five relevant modes of file storage:
    // (bit 2 = uppercase/lower, bit 1 = within a two-digit dir, bit 0 = .cnmt suffix)
    // 000: /000000**/{:032X}.nca
    // 010: /{:032X}.nca
    // 100: /000000**/{:032x}.nca
    // 110: /{:032x}.nca
    // 111: /{:032x}.cnmt.nca
    for (const auto& path : GetNcaRelativePaths(id)) {
        auto file = OpenFileOrDirectoryConcat(dir, path);
        if (file != nullptr) {
            return file;
        }
    }
    return nullptr;
}

static std::optional<NcaID> CheckMapForContentRecord(const ::Common::unordered_map<u64, CNMT>& map, u64 title_id, ContentRecordType type) {
    auto cmnt_iter = map.find(title_id);
    u8 id_offset = 0;

    if (cmnt_iter == map.cend()) {
        const auto program_index = title_id & AOC_TITLE_ID_MASK;
        if (program_index == 0) {
            return std::nullopt;
        }

        cmnt_iter = map.find(title_id & ~AOC_TITLE_ID_MASK);
        if (cmnt_iter == map.cend()) {
            return std::nullopt;
        }

        id_offset = static_cast<u8>(program_index);
    }

    const auto& cnmt = cmnt_iter->second;
    const auto& content_records = cnmt.GetContentRecords();
    const auto iter = std::find_if(content_records.cbegin(), content_records.cend(),
                                   [type, id_offset](const ContentRecord& rec) {
                                       return rec.type == type && rec.id_offset == id_offset;
                                   });
    if (iter != content_records.cend()) {
        return std::make_optional(iter->nca_id);
    }

    if (id_offset != 0) {
        return std::nullopt;
    }

    const auto fallback_iter =
        std::find_if(content_records.cbegin(), content_records.cend(),
                     [type](const ContentRecord& rec) { return rec.type == type; });
    if (fallback_iter == content_records.cend()) {
        return std::nullopt;
    }

    return std::make_optional(fallback_iter->nca_id);
}

std::optional<NcaID> RegisteredCache::GetNcaIDFromMetadata(u64 title_id,
                                                           ContentRecordType type) const {
    std::shared_lock lock(meta_mutex);
    if (type == ContentRecordType::Meta && meta_id.find(title_id) != meta_id.end())
        return meta_id.at(title_id);

    const auto res1 = CheckMapForContentRecord(raw_meta, title_id, type);
    if (res1)
        return res1;
    return CheckMapForContentRecord(meta, title_id, type);
}

std::vector<NcaID> RegisteredCache::AccumulateFiles() const {
    std::vector<NcaID> ids;
    for (const auto& d2_dir : dir->GetSubdirectories()) {
        if (FollowsNcaIdFormat(d2_dir->GetName())) {
            ids.push_back(Common::HexStringToArray<0x10, true>(d2_dir->GetName().substr(0, 0x20)));
            continue;
        }

        if (!FollowsTwoDigitDirFormat(d2_dir->GetName()))
            continue;

        for (const auto& nca_dir : d2_dir->GetSubdirectories()) {
            if (nca_dir == nullptr || !FollowsNcaIdFormat(nca_dir->GetName())) {
                continue;
            }

            ids.push_back(Common::HexStringToArray<0x10, true>(nca_dir->GetName().substr(0, 0x20)));
        }

        for (const auto& nca_file : d2_dir->GetFiles()) {
            if (nca_file == nullptr || !FollowsNcaIdFormat(nca_file->GetName())) {
                continue;
            }

            ids.push_back(
                Common::HexStringToArray<0x10, true>(nca_file->GetName().substr(0, 0x20)));
        }
    }

    for (const auto& d2_file : dir->GetFiles()) {
        if (FollowsNcaIdFormat(d2_file->GetName()))
            ids.push_back(Common::HexStringToArray<0x10, true>(d2_file->GetName().substr(0, 0x20)));
    }
    return ids;
}

void RegisteredCache::ProcessFiles(const std::vector<NcaID>& ids) {
    for (const auto& id : ids) {
        const auto file = GetFileAtID(id);

        if (file == nullptr)
            continue;
        const auto nca = std::make_shared<NCA>(parser(file, id));
        if (nca->GetStatus() != Loader::ResultStatus::Success ||
            nca->GetType() != NCAContentType::Meta || nca->GetSubdirectories().empty()) {
            continue;
        }

        const auto section0 = nca->GetSubdirectories()[0];
        const auto title_id = nca->GetTitleId();

        for (const auto& section0_file : section0->GetFiles()) {
            if (section0_file->GetExtension() != "cnmt")
                continue;

            CNMT parsed_cnmt(section0_file);
            {
                std::unique_lock lock(meta_mutex);
                auto& title_meta_ids = meta_ids[title_id];
                if (std::ranges::find(title_meta_ids, id) == title_meta_ids.end()) {
                    title_meta_ids.push_back(id);
                }
                const auto existing = meta.find(title_id);
                if (existing == meta.end() ||
                    existing->second.GetTitleVersion() <= parsed_cnmt.GetTitleVersion()) {
                    meta.insert_or_assign(title_id, std::move(parsed_cnmt));
                    meta_id.insert_or_assign(title_id, id);
                }
            }
            break;
        }
    }
}

void RegisteredCache::AccumulateRawMeta() {
    const auto meta_dir = dir->GetSubdirectory("yuzu_meta");
    if (meta_dir == nullptr) {
        return;
    }

    for (const auto& file : meta_dir->GetFiles()) {
        if (file->GetExtension() != "cnmt") {
            continue;
        }

        CNMT cnmt(file);
        const u64 title_id = cnmt.GetTitleID();
        std::unique_lock lock(meta_mutex);
        raw_meta.insert_or_assign(title_id, std::move(cnmt));
    }
}

void RegisteredCache::Refresh() {
    {
        std::unique_lock lock(meta_mutex);
        meta.clear();
        meta_id.clear();
        raw_meta.clear();
        meta_ids.clear();
    }
    if (dir == nullptr) {
        return;
    }

    const auto ids = AccumulateFiles();
    ProcessFiles(ids);
    AccumulateRawMeta();
}

RegisteredCache::RegisteredCache(VirtualDir dir_, ContentProviderParsingFunction parsing_function)
    : dir(std::move(dir_)), parser(std::move(parsing_function)) {
    Refresh();
}

RegisteredCache::~RegisteredCache() = default;

bool RegisteredCache::HasEntry(u64 title_id, ContentRecordType type) const {
    return GetEntryRaw(title_id, type) != nullptr;
}

VirtualFile RegisteredCache::GetEntryUnparsed(u64 title_id, ContentRecordType type) const {
    const auto id = GetNcaIDFromMetadata(title_id, type);
    return id ? GetFileAtID(*id) : nullptr;
}

std::optional<u32> RegisteredCache::GetEntryVersion(u64 title_id) const {
    std::shared_lock lock(meta_mutex);
    const auto meta_iter = meta.find(title_id);
    if (meta_iter != meta.cend()) {
        return meta_iter->second.GetTitleVersion();
    }

    const auto raw_meta_iter = raw_meta.find(title_id);
    if (raw_meta_iter != raw_meta.cend()) {
        return raw_meta_iter->second.GetTitleVersion();
    }

    return std::nullopt;
}

VirtualFile RegisteredCache::GetEntryRaw(u64 title_id, ContentRecordType type) const {
    const auto id = GetNcaIDFromMetadata(title_id, type);
    return id ? parser(GetFileAtID(*id), *id) : nullptr;
}

std::unique_ptr<NCA> RegisteredCache::GetEntry(u64 title_id, ContentRecordType type) const {
    const auto raw = GetEntryRaw(title_id, type);
    if (raw == nullptr)
        return nullptr;
    return std::make_unique<NCA>(raw);
}

template <typename T>
void RegisteredCache::IterateAllMetadata(
    std::vector<T>& out, std::function<T(const CNMT&, const ContentRecord&)> proc,
    std::function<bool(const CNMT&, const ContentRecord&)> filter) const {
    std::shared_lock lock(meta_mutex);
    for (const auto& kv : meta) {
        const auto& cnmt = kv.second;
        if (filter(cnmt, EMPTY_META_CONTENT_RECORD))
            out.push_back(proc(cnmt, EMPTY_META_CONTENT_RECORD));
        for (const auto& rec : cnmt.GetContentRecords()) {
            if (GetFileAtID(rec.nca_id) != nullptr && filter(cnmt, rec)) {
                out.push_back(proc(cnmt, rec));
            }
        }
    }
    for (const auto& kv : raw_meta) {
        const auto& cnmt = kv.second;
        for (const auto& rec : cnmt.GetContentRecords()) {
            if (GetFileAtID(rec.nca_id) != nullptr && filter(cnmt, rec)) {
                out.push_back(proc(cnmt, rec));
            }
        }
    }
}

std::vector<ContentProviderEntry> RegisteredCache::ListEntriesFilter(
    std::optional<TitleType> title_type, std::optional<ContentRecordType> record_type,
    std::optional<u64> title_id) const {
    std::vector<ContentProviderEntry> out;
    IterateAllMetadata<ContentProviderEntry>(
        out,
        [](const CNMT& c, const ContentRecord& r) {
            return ContentProviderEntry{c.GetTitleID(), r.type};
        },
        [&title_type, &record_type, &title_id](const CNMT& c, const ContentRecord& r) {
            if (title_type && *title_type != c.GetType())
                return false;
            if (record_type && *record_type != r.type)
                return false;
            if (title_id && *title_id != c.GetTitleID())
                return false;
            return true;
        });
    return out;
}

static std::shared_ptr<NCA> GetNCAFromNSPForID(const NSP& nsp, const NcaID& id) {
    auto file = nsp.GetNCAFileById(id);
    if (file == nullptr) {
        return nullptr;
    }
    return std::make_shared<NCA>(std::move(file));
}

InstallResult RegisteredCache::InstallEntry(const XCI& xci, bool overwrite_if_exists,
                                            const VfsCopyFunction& copy) {
    return InstallEntry(*xci.GetSecurePartitionNSP(), overwrite_if_exists, copy);
}

InstallResult RegisteredCache::InstallEntry(const NSP& nsp, bool overwrite_if_exists,
                                            const VfsCopyFunction& copy) {
    // A container can carry several titles, as a card image holds its game with an update and
    // DLC: each has its own metadata NCA. The base game is not installed; the others are.
    bool has_meta = false;
    bool base_skipped = false;
    bool installed = false;
    bool overwritten = false;
    for (const auto& nca : nsp.GetNCAsCollapsed()) {
        if (nca->GetType() != NCAContentType::Meta) {
            continue;
        }
        has_meta = true;
        const auto result = InstallMeta(nsp, *nca, overwrite_if_exists, copy);
        switch (result) {
        case InstallResult::Success:
            installed = true;
            break;
        case InstallResult::OverwriteExisting:
            installed = true;
            overwritten = true;
            break;
        case InstallResult::ErrorBaseInstall:
            base_skipped = true;
            break;
        default:
            if (installed) {
                LOG_ERROR(Loader,
                          "A title of the container failed to install ({}) after others "
                          "installed",
                          static_cast<int>(result));
                return InstallResult::ErrorPartial;
            }
            return result;
        }
    }

    if (!has_meta) {
        LOG_ERROR(Loader, "The file you are attempting to install does not have a metadata NCA and "
                          "is therefore malformed. Check your encryption keys.");
        return InstallResult::ErrorMetaFailed;
    }
    if (!installed) {
        return base_skipped ? InstallResult::ErrorBaseInstall : InstallResult::ErrorMetaFailed;
    }
    return overwritten ? InstallResult::OverwriteExisting : InstallResult::Success;
}

InstallResult RegisteredCache::InstallMeta(const NSP& nsp, const NCA& meta_nca,
                                           bool overwrite_if_exists, const VfsCopyFunction& copy) {
    const auto meta_id_raw = meta_nca.GetName().substr(0, 32);
    const auto meta_id_data = Common::HexStringToArray<16>(meta_id_raw);

    if (meta_nca.GetSubdirectories().empty()) {
        LOG_ERROR(Loader,
                  "The file you are attempting to install does not contain a section0 within the "
                  "metadata NCA and is therefore malformed. Verify that the file is valid.");
        return InstallResult::ErrorMetaFailed;
    }

    const auto section0 = meta_nca.GetSubdirectories()[0];

    if (section0->GetFiles().empty()) {
        LOG_ERROR(Loader,
                  "The file you are attempting to install does not contain a CNMT within the "
                  "metadata NCA and is therefore malformed. Verify that the file is valid.");
        return InstallResult::ErrorMetaFailed;
    }

    const auto cnmt_file = section0->GetFiles()[0];
    const CNMT cnmt(cnmt_file);

    const auto title_id = cnmt.GetTitleID();
    const auto version = cnmt.GetTitleVersion();

    if (title_id == GetBaseTitleID(title_id) && version == 0) {
        return InstallResult::ErrorBaseInstall;
    }

    std::vector<NcaID> old_ids;
    if (HasEntry(title_id, ContentRecordType::Meta)) {
        LOG_INFO(Loader,
                 "Previously installed entry (v{}) for title_id={:016X} detected! "
                 "Attempting to remove...",
                 GetEntryVersion(title_id).value_or(0), title_id);
        old_ids = {
            GetNcaIDFromMetadata(title_id, ContentRecordType::Meta).value_or(NcaID{}),
            GetNcaIDFromMetadata(title_id, ContentRecordType::Program).value_or(NcaID{}),
            GetNcaIDFromMetadata(title_id, ContentRecordType::Data).value_or(NcaID{}),
            GetNcaIDFromMetadata(title_id, ContentRecordType::Control).value_or(NcaID{}),
            GetNcaIDFromMetadata(title_id, ContentRecordType::HtmlDocument).value_or(NcaID{}),
            GetNcaIDFromMetadata(title_id, ContentRecordType::LegalInformation).value_or(NcaID{}),
        };
    }

    std::vector<std::string> old_meta_files;
    if (const auto meta_dir = dir->GetDirectoryRelative("yuzu_meta")) {
        for (u8 i = 0; i < 0x10; i++) {
            const auto filename = GetCNMTName(TitleType::Update, title_id + i);
            if (meta_dir->GetFile(filename) != nullptr) {
                old_meta_files.push_back(filename);
            }
        }
    }

    bool had_existing = !old_meta_files.empty();
    for (const auto& id : old_ids) {
        if (FindExistingNca(dir, id)) {
            had_existing = true;
            break;
        }
    }

    struct InstalledNca {
        NcaID id;
        bool preexisting = false;
    };
    struct SubPatchMeta {
        std::string name;
        std::string backup_name;
        bool had_old = false;
    };
    std::vector<InstalledNca> installed;
    std::vector<SubPatchMeta> sub_meta_snapshots;
    std::vector<std::string> written_meta_files;

    const auto rollback_new = [this, &installed] {
        for (auto it = installed.rbegin(); it != installed.rend(); ++it) {
            if (!it->preexisting) {
                DeleteAllExistingNcas(dir, it->id);
            }
        }
    };
    const auto restore_sub_meta = [this, &sub_meta_snapshots] {
        if (sub_meta_snapshots.empty()) {
            return;
        }
        const auto meta_dir = dir->CreateDirectoryRelative("yuzu_meta");
        if (meta_dir == nullptr) {
            LOG_ERROR(Loader, "Could not open yuzu_meta to restore replaced metadata");
            return;
        }
        for (auto it = sub_meta_snapshots.rbegin(); it != sub_meta_snapshots.rend(); ++it) {
            if (meta_dir->GetFile(it->name) != nullptr &&
                !meta_dir->DeleteFile(it->name)) {
                LOG_ERROR(Loader, "Could not remove the replaced metadata {}", it->name);
            }
            if (!it->had_old) {
                continue;
            }
            const auto backup = meta_dir->GetFile(it->backup_name);
            if (backup == nullptr || !backup->Rename(it->name)) {
                LOG_ERROR(Loader, "Could not restore the replaced metadata {}", it->name);
            }
        }
    };
    const auto rollback = [this, &rollback_new, &restore_sub_meta] {
        rollback_new();
        restore_sub_meta();
        Refresh();
    };
    const auto install_nca = [this, &copy, overwrite_if_exists,
                              &installed](const NCA& nca, const NcaID& id) {
        const bool preexisting = FindExistingNca(dir, id).has_value();
        const auto result = RawInstallNCA(nca, copy, overwrite_if_exists, id);
        if (result == InstallResult::Success) {
            installed.push_back({id, preexisting});
        }
        return result;
    };

    // Install Metadata File
    const auto meta_result = install_nca(meta_nca, meta_id_data);
    if (meta_result != InstallResult::Success) {
        rollback();
        return meta_result;
    }

    // Install all the other NCAs
    for (const auto& record : cnmt.GetContentRecords()) {
        // Ignore DeltaFragments, they are not useful to us
        if (record.type == ContentRecordType::DeltaFragment) {
            continue;
        }
        const auto nca = GetNCAFromNSPForID(nsp, record.nca_id);
        if (nca == nullptr) {
            rollback();
            return InstallResult::ErrorCopyFailed;
        }
        if (nca->GetStatus() == Loader::ResultStatus::ErrorMissingBKTRBaseRomFS &&
            nca->GetTitleId() != title_id) {
            // Create fake cnmt for patch to multiprogram application
            const bool preexisting = FindExistingNca(dir, record.nca_id).has_value();
            const std::string sub_meta_name =
                GetCNMTName(cnmt.GetType(), nca->GetTitleId());
            const bool first_for_sub_title =
                std::ranges::find(written_meta_files, sub_meta_name) == written_meta_files.end();
            if (first_for_sub_title) {
                SubPatchMeta snapshot;
                snapshot.name = sub_meta_name;
                snapshot.backup_name = sub_meta_name + ".bak";
                if (const auto meta_dir = dir->GetDirectoryRelative("yuzu_meta")) {
                    if (const auto file = meta_dir->GetFile(snapshot.name)) {
                        const CNMT old_sub_cnmt{file};
                        for (const auto& old_record : old_sub_cnmt.GetContentRecords()) {
                            old_ids.push_back(old_record.nca_id);
                        }
                        if (meta_dir->GetFile(snapshot.backup_name) != nullptr &&
                            !meta_dir->DeleteFile(snapshot.backup_name)) {
                            LOG_ERROR(Loader, "Could not remove the stale metadata backup {}",
                                      snapshot.backup_name);
                            rollback();
                            return InstallResult::ErrorMetaFailed;
                        }
                        if (!file->Rename(snapshot.backup_name)) {
                            LOG_ERROR(Loader, "Could not move the replaced metadata {} aside",
                                      snapshot.name);
                            rollback();
                            return InstallResult::ErrorMetaFailed;
                        }
                        snapshot.had_old = true;
                    } else if (const auto backup = meta_dir->GetFile(snapshot.backup_name)) {
                        const CNMT old_sub_cnmt{backup};
                        for (const auto& old_record : old_sub_cnmt.GetContentRecords()) {
                            old_ids.push_back(old_record.nca_id);
                        }
                        snapshot.had_old = true;
                    }
                }
                sub_meta_snapshots.push_back(std::move(snapshot));
            }
            const auto sub_nca_result =
                InstallEntry(*nca, cnmt.GetHeader(), record, overwrite_if_exists, copy);
            if (sub_nca_result != InstallResult::Success) {
                rollback();
                return sub_nca_result;
            }
            installed.push_back({record.nca_id, preexisting});
            if (first_for_sub_title) {
                written_meta_files.push_back(sub_meta_name);
            }
            continue;
        }
        const auto nca_result = install_nca(*nca, record.nca_id);
        if (nca_result != InstallResult::Success) {
            rollback();
            return nca_result;
        }
    }

    std::vector<NcaID> tracked_meta_ids;
    {
        std::shared_lock lock(meta_mutex);
        if (const auto it = meta_ids.find(title_id); it != meta_ids.end()) {
            tracked_meta_ids = it->second;
        }
    }
    for (const auto& id : tracked_meta_ids) {
        if (id == meta_id_data || std::ranges::find(old_ids, id) != old_ids.end()) {
            continue;
        }
        std::vector<NcaID> content_ids;
        if (!CollectMetaContentIds(title_id, id, content_ids)) {
            continue;
        }
        old_ids.push_back(id);
        old_ids.insert(old_ids.end(), content_ids.begin(), content_ids.end());
    }

    for (const auto& id : old_ids) {
        const bool replaced = std::ranges::any_of(installed, [&id](const InstalledNca& entry) {
            return entry.id == id;
        });
        if (!replaced) {
            DeleteAllExistingNcas(dir, id);
        }
        if (!DeleteNcaTemporaryEntries(dir, id)) {
            LOG_WARNING(Loader, "Could not remove a temporary NCA entry for {}",
                        Common::HexToString(id, false));
        }
    }
    if (!old_meta_files.empty()) {
        if (const auto meta_dir = dir->GetDirectoryRelative("yuzu_meta")) {
            for (const auto& filename : old_meta_files) {
                if (std::ranges::find(written_meta_files, filename) != written_meta_files.end()) {
                    continue;
                }
                if (meta_dir->GetFile(filename) != nullptr) {
                    meta_dir->DeleteFile(filename);
                }
            }
        }
    }
    if (const auto meta_dir = dir->GetDirectoryRelative("yuzu_meta")) {
        for (const auto& snapshot : sub_meta_snapshots) {
            if (!snapshot.had_old) {
                continue;
            }
            if (meta_dir->GetFile(snapshot.backup_name) != nullptr &&
                !meta_dir->DeleteFile(snapshot.backup_name)) {
                LOG_WARNING(Loader, "Could not remove the replaced metadata copy {}",
                            snapshot.backup_name);
            }
        }
    }

    Refresh();
    if (had_existing) {
        return InstallResult::OverwriteExisting;
    }
    return InstallResult::Success;
}

InstallResult RegisteredCache::InstallEntry(const NCA& nca, TitleType type,
                                            bool overwrite_if_exists, const VfsCopyFunction& copy) {
    const CNMTHeader header{
        .title_id = nca.GetTitleId(),
        .title_version = 0,
        .type = type,
        .reserved = {},
        .table_offset = 0x10,
        .number_content_entries = 1,
        .number_meta_entries = 0,
        .attributes = 0,
        .reserved2 = {},
        .is_committed = 0,
        .required_download_system_version = 0,
        .reserved3 = {},
    };
    const OptionalHeader opt_header{0, 0};
    ContentRecord c_rec{{}, {}, {}, GetCRTypeFromNCAType(nca.GetType()), {}};
    const auto& data = nca.GetBaseFile()->ReadBytes(0x100000);

    u32 hash_len = 0;
    EVP_Digest(data.data(), data.size(), c_rec.hash.data(), &hash_len, EVP_sha256(), nullptr);

    LOG_DEBUG(Loader, "Decoded {} bytes, nca {}", hash_len, nca.GetName());

    std::memcpy(&c_rec.nca_id, &c_rec.hash, 16);
    const CNMT new_cnmt(header, opt_header, {c_rec}, {});
    if (!RawInstallMeta(new_cnmt)) {
        return InstallResult::ErrorMetaFailed;
    }
    return RawInstallNCA(nca, copy, overwrite_if_exists, c_rec.nca_id);
}

InstallResult RegisteredCache::InstallEntry(const NCA& nca, const CNMTHeader& base_header,
                                            const ContentRecord& base_record,
                                            bool overwrite_if_exists, const VfsCopyFunction& copy) {
    const CNMTHeader header{
        .title_id = nca.GetTitleId(),
        .title_version = base_header.title_version,
        .type = base_header.type,
        .reserved = {},
        .table_offset = 0x10,
        .number_content_entries = 1,
        .number_meta_entries = 0,
        .attributes = 0,
        .reserved2 = {},
        .is_committed = 0,
        .required_download_system_version = 0,
        .reserved3 = {},
    };
    const OptionalHeader opt_header{0, 0};
    const CNMT new_cnmt(header, opt_header, {base_record}, {});
    if (!RawInstallMeta(new_cnmt)) {
        return InstallResult::ErrorMetaFailed;
    }
    return RawInstallNCA(nca, copy, overwrite_if_exists, base_record.nca_id);
}

bool RegisteredCache::RemoveExistingEntry(u64 title_id) const {
    bool removed_data = false;

    const auto delete_nca = [this](const NcaID& id) {
        const bool removed = DeleteAllExistingNcas(dir, id);
        if (!DeleteNcaTemporaryEntries(dir, id)) {
            LOG_WARNING(Loader, "Could not remove a temporary NCA entry for {}",
                        Common::HexToString(id, false));
        }
        return removed;
    };

    // If an entry exists in the registered cache, remove it
    if (HasEntry(title_id, ContentRecordType::Meta)) {
        LOG_INFO(Loader,
                 "Previously installed entry (v{}) for title_id={:016X} detected! "
                 "Attempting to remove...",
                 GetEntryVersion(title_id).value_or(0), title_id);

        // Get all the ncas associated with the current CNMT and delete them
        const auto meta_old_id =
            GetNcaIDFromMetadata(title_id, ContentRecordType::Meta).value_or(NcaID{});
        const auto program_id =
            GetNcaIDFromMetadata(title_id, ContentRecordType::Program).value_or(NcaID{});
        const auto data_id =
            GetNcaIDFromMetadata(title_id, ContentRecordType::Data).value_or(NcaID{});
        const auto control_id =
            GetNcaIDFromMetadata(title_id, ContentRecordType::Control).value_or(NcaID{});
        const auto html_id =
            GetNcaIDFromMetadata(title_id, ContentRecordType::HtmlDocument).value_or(NcaID{});
        const auto legal_id =
            GetNcaIDFromMetadata(title_id, ContentRecordType::LegalInformation).value_or(NcaID{});

        const auto deleted_meta = delete_nca(meta_old_id);
        const auto deleted_program = delete_nca(program_id);
        const auto deleted_data = delete_nca(data_id);
        const auto deleted_control = delete_nca(control_id);
        const auto deleted_html = delete_nca(html_id);
        const auto deleted_legal = delete_nca(legal_id);

        removed_data |= (deleted_meta || deleted_program || deleted_data || deleted_control ||
                         deleted_html || deleted_legal);

        std::vector<NcaID> tracked_meta_ids;
        {
            std::shared_lock lock(meta_mutex);
            if (const auto it = meta_ids.find(title_id); it != meta_ids.end()) {
                tracked_meta_ids = it->second;
            }
        }
        for (const auto& id : tracked_meta_ids) {
            if (id == meta_old_id) {
                continue;
            }
            std::vector<NcaID> content_ids;
            CollectMetaContentIds(title_id, id, content_ids);
            removed_data |= delete_nca(id);
            for (const auto& content_id : content_ids) {
                removed_data |= delete_nca(content_id);
            }
        }
    }

    // If patch entries for any program exist in the yuzu_meta directory, remove them
    for (u8 i = 0; i < 0x10; i++) {
        const auto meta_dir = dir->CreateDirectoryRelative("yuzu_meta");
        const auto filename = GetCNMTName(TitleType::Update, title_id + i);
        if (meta_dir->GetFile(filename)) {
            removed_data |= meta_dir->DeleteFile(filename);
        }
    }

    return removed_data;
}

bool RegisteredCache::Delete(const NcaID& id) const {
    bool found = false;
    const bool removed = DeleteAllExistingNcas(dir, id, &found);
    if (!DeleteNcaTemporaryEntries(dir, id)) {
        LOG_WARNING(Loader, "Could not remove a temporary NCA entry for {}",
                    Common::HexToString(id, false));
    }
    return found ? removed : true;
}

InstallResult RegisteredCache::RawInstallNCA(const NCA& nca, const VfsCopyFunction& copy,
                                             bool overwrite_if_exists,
                                             std::optional<NcaID> override_id) {
    const auto in = nca.GetBaseFile();
    Core::Crypto::SHA256Hash hash{};

    // Calculate NcaID
    // NOTE: Because computing the SHA256 of an entire NCA is quite expensive (especially if the
    // game is massive), we're going to cheat and only hash the first MB of the NCA.
    // Also, for XCIs the NcaID matters, so if the override id isn't none, use that.
    NcaID id{};
    if (override_id) {
        id = *override_id;
    } else {
        const auto& data = in->ReadBytes(0x100000);

        u32 hash_len = 0;
        EVP_Digest(data.data(), data.size(), hash.data(), &hash_len, EVP_sha256(), nullptr);

        LOG_DEBUG(Loader, "Decoded {} bytes, nca {}", hash_len, nca.GetName());

        memcpy(id.data(), hash.data(), 16);
    }

    const auto existing = FindExistingNca(dir, id);
    if (existing && !overwrite_if_exists) {
        LOG_WARNING(Loader, "Attempting to overwrite existing NCA. Skipping...");
        return InstallResult::ErrorAlreadyExists;
    }

    const std::string path = GetRelativePathFromNcaID(id, false, true, false);
    const std::string staging_path = path + ".tmp";
    auto out = dir->CreateFileRelative(staging_path);
    if (out == nullptr) {
        return InstallResult::ErrorCopyFailed;
    }

    const auto discard_staging = [&out, &staging_path] {
        const auto parent = out->GetContainingDirectory();
        out->Resize(0);
        out.reset();
        if (parent != nullptr) {
            parent->DeleteFile(Common::FS::GetFilename(staging_path));
        }
    };

    if (!copy(in, out, VFS_RC_LARGE_COPY_BLOCK) || !out->Flush() ||
        out->GetSize() != in->GetSize()) {
        discard_staging();
        return InstallResult::ErrorCopyFailed;
    }

    struct MovedNca {
        std::string path;
        bool is_directory = false;
        VirtualDir parent;
        std::string old_name;
        std::string backup_name;
    };
    std::vector<MovedNca> moved;

    const auto restore_moved = [&moved] {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            bool restored = false;
            if (it->is_directory) {
                const auto entry = it->parent->GetDirectoryRelative(it->backup_name);
                restored = entry != nullptr && entry->Rename(it->old_name);
            } else {
                const auto entry = it->parent->GetFile(it->backup_name);
                restored = entry != nullptr && entry->Rename(it->old_name);
            }
            if (!restored) {
                LOG_ERROR(Loader, "Could not restore the replaced NCA {}", it->path);
            }
        }
    };

    const auto remove_backup = [](const VirtualDir& parent, const std::string& name) {
        if (parent->GetFile(name) != nullptr) {
            return parent->DeleteFile(name);
        }
        if (parent->GetDirectoryRelative(name) != nullptr) {
            return parent->DeleteSubdirectoryRecursive(name);
        }
        return true;
    };

    if (existing) {
        LOG_WARNING(Loader, "Overwriting existing NCA...");
        for (const auto& path_to_replace : GetNcaRelativePaths(id)) {
            const std::string old_name{Common::FS::GetFilename(path_to_replace)};
            const auto backup_name = old_name + ".bak";
            if (const auto file = dir->GetFileRelative(path_to_replace)) {
                const auto parent = file->GetContainingDirectory();
                if (parent == nullptr) {
                    restore_moved();
                    discard_staging();
                    return InstallResult::ErrorCopyFailed;
                }
                remove_backup(parent, backup_name);
                if (!file->Rename(backup_name)) {
                    restore_moved();
                    discard_staging();
                    return InstallResult::ErrorCopyFailed;
                }
                moved.push_back({path_to_replace, false, parent, old_name, backup_name});
                continue;
            }
            const auto directory = dir->GetDirectoryRelative(path_to_replace);
            if (directory == nullptr) {
                continue;
            }
            const auto parent = directory->GetParentDirectory();
            if (parent == nullptr) {
                restore_moved();
                discard_staging();
                return InstallResult::ErrorCopyFailed;
            }
            remove_backup(parent, backup_name);
            if (!directory->Rename(backup_name)) {
                restore_moved();
                discard_staging();
                return InstallResult::ErrorCopyFailed;
            }
            moved.push_back({path_to_replace, true, parent, old_name, backup_name});
        }
    }

    if (!out->Rename(Common::FS::GetFilename(path))) {
        restore_moved();
        discard_staging();
        return InstallResult::ErrorCopyFailed;
    }
    out.reset();

    for (const auto& entry : moved) {
        if (!remove_backup(entry.parent, entry.backup_name)) {
            LOG_WARNING(Loader, "Could not remove the replaced NCA copy {}", entry.backup_name);
        }
    }
    if (!DeleteNcaTemporaryEntries(dir, id)) {
        LOG_WARNING(Loader, "Could not remove a temporary NCA entry for {}",
                    Common::HexToString(id, false));
    }
    return InstallResult::Success;
}

bool RegisteredCache::CollectMetaContentIds(u64 title_id, const NcaID& id,
                                            std::vector<NcaID>& out) const {
    const auto file = GetFileAtID(id);
    if (file == nullptr) {
        return false;
    }
    const auto parsed = parser(file, id);
    if (parsed == nullptr) {
        return false;
    }
    const NCA nca{parsed};
    if (nca.GetStatus() != Loader::ResultStatus::Success ||
        nca.GetType() != NCAContentType::Meta || nca.GetSubdirectories().empty()) {
        return false;
    }
    for (const auto& section0_file : nca.GetSubdirectories()[0]->GetFiles()) {
        if (section0_file->GetExtension() != "cnmt") {
            continue;
        }
        const CNMT cnmt(section0_file);
        if (cnmt.GetTitleID() != title_id) {
            return false;
        }
        for (const auto& record : cnmt.GetContentRecords()) {
            out.push_back(record.nca_id);
        }
        return true;
    }
    return false;
}

bool RegisteredCache::RawInstallMeta(const CNMT& cnmt) {
    // Reasoning behind this method can be found in the comment for InstallEntry, NCA overload.
    const auto meta_dir = dir->CreateDirectoryRelative("yuzu_meta");
    if (meta_dir == nullptr) {
        return false;
    }
    const auto filename = GetCNMTName(cnmt.GetType(), cnmt.GetTitleID());
    const auto temp_name = filename + ".tmp";
    const auto backup_name = filename + ".meta.bak";

    if (meta_dir->GetFile(filename) == nullptr) {
        if (const auto stale_backup = meta_dir->GetFile(backup_name)) {
            if (meta_dir->GetFile(temp_name) != nullptr) {
                if (!stale_backup->Rename(filename)) {
                    LOG_ERROR(Loader, "Could not restore the metadata backup {}", backup_name);
                    return false;
                }
            } else if (!meta_dir->DeleteFile(backup_name)) {
                LOG_WARNING(Loader, "Could not remove the stale metadata backup {}", backup_name);
            }
        }
    }

    std::vector<u8> buffer;
    bool needs_write = true;
    if (const auto existing = meta_dir->GetFile(filename)) {
        CNMT old_cnmt(existing);
        // Returns true on change
        if (old_cnmt.UnionRecords(cnmt)) {
            buffer = old_cnmt.Serialize();
        } else {
            needs_write = false;
        }
    } else {
        buffer = cnmt.Serialize();
    }

    if (needs_write) {
        if (meta_dir->GetFile(temp_name) != nullptr && !meta_dir->DeleteFile(temp_name)) {
            return false;
        }
        auto out = meta_dir->CreateFile(temp_name);
        if (out == nullptr) {
            return false;
        }
        const auto discard_temp = [&out, &meta_dir, &temp_name] {
            out.reset();
            meta_dir->DeleteFile(temp_name);
        };
        if (!out->Resize(buffer.size()) || out->WriteBytes(buffer) != buffer.size() ||
            !out->Flush() || out->GetSize() != buffer.size()) {
            discard_temp();
            return false;
        }

        bool moved_old = false;
        if (const auto existing = meta_dir->GetFile(filename)) {
            if (meta_dir->GetFile(backup_name) != nullptr &&
                !meta_dir->DeleteFile(backup_name)) {
                discard_temp();
                return false;
            }
            if (!existing->Rename(backup_name)) {
                discard_temp();
                return false;
            }
            moved_old = true;
        }
        if (!out->Rename(filename)) {
            if (moved_old) {
                const auto backup = meta_dir->GetFile(backup_name);
                if (backup == nullptr || !backup->Rename(filename)) {
                    LOG_ERROR(Loader, "Could not restore the metadata backup {}", backup_name);
                    out.reset();
                    return false;
                }
            }
            discard_temp();
            return false;
        }
        out.reset();
        if (moved_old) {
            if (meta_dir->GetFile(backup_name) != nullptr &&
                !meta_dir->DeleteFile(backup_name)) {
                LOG_WARNING(Loader, "Could not remove the metadata backup {}", backup_name);
            }
        }
    }

    Refresh();
    std::shared_lock lock(meta_mutex);
    return std::find_if(raw_meta.begin(), raw_meta.end(), [&cnmt](const std::pair<u64, CNMT>& kv) {
        return kv.second.GetType() == cnmt.GetType() && kv.second.GetTitleID() == cnmt.GetTitleID();
    }) != raw_meta.end();
}

ContentProviderUnion::ContentProviderUnion() = default;

ContentProviderUnion::~ContentProviderUnion() = default;

void ContentProviderUnion::SetSlot(ContentProviderUnionSlot slot,
                                   std::shared_ptr<ContentProvider> provider) {
    ASSERT(provider.get() != this);
    std::shared_ptr<ContentProvider> old;
    {
        std::unique_lock lock(mutex);
        old = std::move(providers[size_t(slot)]);
        providers[size_t(slot)] = std::move(provider);
    }
}

void ContentProviderUnion::SetSlot(ContentProviderUnionSlot slot, ContentProvider* provider) {
    ASSERT(provider != this);
    SetSlot(slot, provider != nullptr
                      ? std::shared_ptr<ContentProvider>{std::shared_ptr<void>{}, provider}
                      : std::shared_ptr<ContentProvider>{});
}

void ContentProviderUnion::SetSlot(ContentProviderUnionSlot slot, std::nullptr_t) {
    SetSlot(slot, std::shared_ptr<ContentProvider>{});
}

void ContentProviderUnion::SetSlots(std::span<const SlotProvider> slots) {
    std::array<std::shared_ptr<ContentProvider>, size_t(ContentProviderUnionSlot::Count)>
        displaced{};
    {
        std::unique_lock lock(mutex);
        for (const auto& [slot, provider] : slots) {
            ASSERT(provider.get() != this);
            const auto index = size_t(slot);
            if (!displaced[index]) {
                displaced[index] = std::move(providers[index]);
            }
            providers[index] = provider;
        }
    }
}

void ContentProviderUnion::Refresh() {
    std::shared_lock lock(mutex);
    for (const auto& e : providers)
        if (e != nullptr)
            e->Refresh();
}

bool ContentProviderUnion::HasEntry(u64 title_id, ContentRecordType type) const {
    std::shared_lock lock(mutex);
    for (const auto& e : providers)
        if (e && e->HasEntry(title_id, type))
            return true;
    return false;
}

std::optional<u32> ContentProviderUnion::GetEntryVersion(u64 title_id) const {
    std::shared_lock lock(mutex);
    for (const auto& e : providers) {
        if (e == nullptr)
            continue;
        if (auto const res = e->GetEntryVersion(title_id); res != std::nullopt)
            return res;
    }
    return std::nullopt;
}

VirtualFile ContentProviderUnion::GetEntryUnparsed(u64 title_id, ContentRecordType type) const {
    std::shared_lock lock(mutex);
    for (const auto& e : providers) {
        if (e == nullptr)
            continue;
        if (auto const res = e->GetEntryUnparsed(title_id, type); res != nullptr)
            return res;
    }
    return nullptr;
}

VirtualFile ContentProviderUnion::GetEntryRaw(u64 title_id, ContentRecordType type) const {
    std::shared_lock lock(mutex);
    for (const auto& e : providers) {
        if (e == nullptr)
            continue;
        if (auto const res = e->GetEntryRaw(title_id, type); res != nullptr)
            return res;
    }
    return nullptr;
}

std::unique_ptr<NCA> ContentProviderUnion::GetEntry(u64 title_id, ContentRecordType type) const {
    std::shared_lock lock(mutex);
    for (const auto& e : providers) {
        if (e == nullptr)
            continue;
        if (auto res = e->GetEntry(title_id, type); res != nullptr)
            return res;
    }
    return nullptr;
}

std::vector<ContentProviderEntry> ContentProviderUnion::ListEntriesFilter(std::optional<TitleType> title_type, std::optional<ContentRecordType> record_type, std::optional<u64> title_id) const {
    std::vector<ContentProviderEntry> out;
    {
        std::shared_lock lock(mutex);
        for (auto const& e : providers) {
            if (e != nullptr) {
                auto const vec = e->ListEntriesFilter(title_type, record_type, title_id);
                std::copy(vec.begin(), vec.end(), std::back_inserter(out));
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::pair<ContentProviderUnionSlot, ContentProviderEntry>> ContentProviderUnion::ListEntriesFilterOrigin(std::optional<ContentProviderUnionSlot> origin, std::optional<TitleType> title_type, std::optional<ContentRecordType> record_type, std::optional<u64> title_id) const {
    std::vector<std::pair<ContentProviderUnionSlot, ContentProviderEntry>> out;

    {
        std::shared_lock lock(mutex);
        for (size_t i = 0; i < providers.size(); ++i) {
            auto const& e = providers[i];
            if (e == nullptr)
                continue;
            if (origin.has_value() && *origin != ContentProviderUnionSlot(i))
                continue;
            auto const vec = e->ListEntriesFilter(title_type, record_type, title_id);
            std::transform(vec.begin(), vec.end(), std::back_inserter(out), [i](const ContentProviderEntry& entry) {
                return std::make_pair(ContentProviderUnionSlot(i), entry);
            });
        }
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::optional<ContentProviderUnionSlot> ContentProviderUnion::GetSlotForEntry(u64 title_id, ContentRecordType type) const {
    std::shared_lock lock(mutex);
    for (size_t i = 0; i < providers.size(); ++i) {
        auto const& e = providers[i];
        if (e != nullptr && e->HasEntry(title_id, type))
            return {ContentProviderUnionSlot(i)};
    }
    return std::nullopt;
}

std::shared_ptr<const ExternalContentProvider> ContentProviderUnion::GetExternalProvider() const {
    std::shared_lock lock(mutex);
    return std::static_pointer_cast<const ExternalContentProvider>(
        providers[size_t(ContentProviderUnionSlot::External)]);
}

std::shared_ptr<const ContentProvider> ContentProviderUnion::GetSlotProvider(
    ContentProviderUnionSlot slot) const {
    std::shared_lock lock(mutex);
    return providers[size_t(slot)];
}

ManualContentProvider::ManualContentProvider(
    std::function<std::vector<u8>(u64)> read_application_icon_)
    : read_application_icon(std::move(read_application_icon_)) {}

ManualContentProvider::~ManualContentProvider() = default;

void ManualContentProvider::AddEntry(TitleType title_type, ContentRecordType content_type, u64 title_id, VirtualFile file) {
    std::unique_lock lock(mutex);
    entries.insert_or_assign({title_type, content_type, title_id}, std::move(file));
}

void ManualContentProvider::AddEntryWithVersion(TitleType title_type, ContentRecordType content_type,
                                                u64 title_id, u32 version,
                                                const std::string& version_string, VirtualFile file) {
    std::unique_lock lock(mutex);
    if (title_type == TitleType::Update) {
        if (content_type >= ContentRecordType::Count) {
            return;
        }

        auto it = std::find_if(multi_version_entries.begin(), multi_version_entries.end(), [title_id, version](const ExternalUpdateEntry& entry) {
            return entry.title_id == title_id && entry.version == version;
        });

        if (it != multi_version_entries.end()) {
            // Update existing entry
            it->files[size_t(content_type)] = file;
            if (!version_string.empty()) {
                it->version_string = version_string;
            }
        } else {
            // Add new entry
            ExternalUpdateEntry new_entry;
            new_entry.title_id = title_id;
            new_entry.version = version;
            new_entry.version_string = version_string;
            new_entry.files[size_t(content_type)] = file;
            multi_version_entries.push_back(new_entry);
        }

        auto existing = entries.find({title_type, content_type, title_id});
        if (existing == entries.end()) {
            entries.insert_or_assign({title_type, content_type, title_id}, file);
        } else {
            // Check if this version is higher
            for (const auto& entry : multi_version_entries) {
                if (entry.title_id == title_id && entry.version > version) {
                    return; // Don't replace with lower version
                }
            }
            entries.insert_or_assign({title_type, content_type, title_id}, file);
        }
    } else {
        entries.insert_or_assign({title_type, content_type, title_id}, file);
    }
}

VirtualFile ManualContentProvider::AddLooseAddOn(u64 title_id, VirtualDir romfs) {
    if (romfs == nullptr) {
        romfs = std::make_shared<VectorVfsDirectory>();
    }
    auto content = BuildAddOnContentNca(title_id, CreateRomFS(std::move(romfs)));
    AddEntry(TitleType::AOC, ContentRecordType::Data, title_id, content);
    return content;
}

bool ManualContentProvider::AddEntriesFromContainer(VirtualFile file, bool only_content,
                                                    std::optional<u64> base_program_id,
                                                    const ScanObserver* observer) {
    if (NupContainer::IsNupFile(file)) {
        // A NUP holds loose trees: its add-ons are served as decrypted add-on NCAs, newest
        // version per title (as in Eglantine-Community/Eglantine#724). Its updates are left to
        // the NUP loader, which merges them into the program's RomFS. A Switch 2 Edition's
        // add-ons can keep the Switch 1 application's ID (as in jpasqui/Eglantine#1).
        NupContainer nup{file};
        if (nup.GetStatus() != Loader::ResultStatus::Success) {
            return false;
        }
        const auto& packages = nup.GetPackages();
        std::map<u64, std::size_t> newest;
        for (std::size_t i = 0; i < packages.size(); ++i) {
            const auto& package = packages[i];
            if (package.kind != NupContainer::PackageKind::Addon ||
                (base_program_id && !IsAddOnOf(package.title_id, *base_program_id))) {
                continue;
            }
            const auto [it, inserted] = newest.try_emplace(package.title_id, i);
            if (!inserted && package.version > packages[it->second].version) {
                it->second = i;
            }
        }
        for (const auto& [title_id, index] : newest) {
            const auto content = AddLooseAddOn(title_id, nup.GetRomFSDir(index));
            if (observer && observer->entry) {
                observer->entry(TitleType::AOC, ContentRecordType::Data, title_id, 0, {},
                                content);
            }
        }
        return !newest.empty();
    }

    const auto nsp = OpenExternalContainer(file, Loader::FileType::Unknown);
    if (!nsp) {
        return false;
    }

    if (observer && observer->ticket && !nsp->IsExtractedType()) {
        for (const auto& entry : nsp->GetFiles()) {
            if (entry && entry->GetExtension() == "tik") {
                observer->ticket(entry);
            }
        }
    }

    return ForEachContainerEntry(
        nsp, only_content, base_program_id,
        [this, observer](TitleType title_type, ContentRecordType content_type, u64 title_id,
                         const VirtualFile& entry_file, u32 version,
                         const std::string& version_string) {
            if (title_type == TitleType::Update) {
                AddEntryWithVersion(title_type, content_type, title_id, version, version_string,
                                    entry_file);
            } else {
                AddEntry(title_type, content_type, title_id, entry_file);
            }
            if (observer && observer->entry) {
                observer->entry(title_type, content_type, title_id, version, version_string,
                                entry_file);
            }
        });
}

void ManualContentProvider::ClearAllEntries() {
    decltype(entries) old_entries;
    decltype(multi_version_entries) old_multi;
    {
        std::unique_lock lock(mutex);
        old_entries.swap(entries);
        old_multi.swap(multi_version_entries);
    }
}

void ManualContentProvider::ReplaceApplicationPaths(GameListApplicationPaths paths) {
    GameListApplicationPaths old_paths;
    {
        std::unique_lock lock(mutex);
        old_paths = std::move(application_paths);
        application_paths = std::move(paths);
    }
}

void ManualContentProvider::AddApplicationPaths(const GameListApplicationPaths& paths) {
    std::unique_lock lock(mutex);
    for (const auto& [program_id, path] : paths) {
        application_paths.try_emplace(program_id, path);
    }
}

std::optional<std::string> ManualContentProvider::GetApplicationPath(u64 program_id) const {
    std::shared_lock lock(mutex);
    const auto it = application_paths.find(program_id);
    return it != application_paths.end() ? std::optional{it->second} : std::nullopt;
}

std::vector<u8> ManualContentProvider::ReadApplicationIcon(u64 program_id) const {
    return read_application_icon ? read_application_icon(program_id) : std::vector<u8>{};
}

std::vector<u64> ManualContentProvider::ListApplicationFiles() const {
    std::shared_lock lock(mutex);
    std::vector<u64> program_ids;
    program_ids.reserve(application_paths.size());
    for (const auto& [program_id, path] : application_paths) {
        program_ids.push_back(program_id);
    }
    return program_ids;
}

void ManualContentProvider::Refresh() {}

bool ManualContentProvider::HasEntry(u64 title_id, ContentRecordType type) const {
    return GetEntryRaw(title_id, type) != nullptr;
}

std::optional<u32> ManualContentProvider::GetEntryVersion(u64 title_id) const {
    return std::nullopt;
}

VirtualFile ManualContentProvider::GetEntryUnparsed(u64 title_id, ContentRecordType type) const {
    return GetEntryRaw(title_id, type);
}

VirtualFile ManualContentProvider::GetEntryRaw(u64 title_id, ContentRecordType type) const {
    std::shared_lock lock(mutex);
    const auto iter =
        std::find_if(entries.begin(), entries.end(), [title_id, type](const auto& entry) {
            const auto content_type = std::get<1>(entry.first);
            const auto e_title_id = std::get<2>(entry.first);
            return content_type == type && e_title_id == title_id;
        });
    if (iter == entries.end())
        return nullptr;
    return iter->second;
}

std::unique_ptr<NCA> ManualContentProvider::GetEntry(u64 title_id, ContentRecordType type) const {
    const auto res = GetEntryRaw(title_id, type);
    if (res == nullptr)
        return nullptr;
    return std::make_unique<NCA>(res);
}

std::vector<ContentProviderEntry> ManualContentProvider::ListEntriesFilter(
    std::optional<TitleType> title_type, std::optional<ContentRecordType> record_type,
    std::optional<u64> title_id) const {
    std::vector<ContentProviderEntry> out;
    {
        std::shared_lock lock(mutex);
        for (const auto& entry : entries) {
            const auto [e_title_type, e_content_type, e_title_id] = entry.first;
            if ((title_type == std::nullopt || e_title_type == *title_type) &&
                (record_type == std::nullopt || e_content_type == *record_type) &&
                (title_id == std::nullopt || e_title_id == *title_id)) {
                out.emplace_back(ContentProviderEntry{e_title_id, e_content_type});
            }
        }
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<ExternalUpdateEntry> ManualContentProvider::ListUpdateVersions(u64 title_id) const {
    std::vector<ExternalUpdateEntry> out;
    {
        std::shared_lock lock(mutex);
        for (const auto& entry : multi_version_entries) {
            if (entry.title_id == title_id) {
                out.push_back(entry);
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const ExternalUpdateEntry& a, const ExternalUpdateEntry& b) {
        return a.version > b.version;
    });

    return out;
}

VirtualFile ManualContentProvider::GetEntryForVersion(u64 title_id, ContentRecordType type, u32 version) const {
    std::shared_lock lock(mutex);
    for (const auto& entry : multi_version_entries) {
        if (entry.title_id == title_id && entry.version == version) {
            if (auto const p = entry.files[size_t(type)])
                return p;
        }
    }
    return nullptr;
}

ExternalContentProvider::ExternalContentProvider(std::vector<VirtualDir> load_directories)
    : load_dirs(std::move(load_directories)) {
    ExternalContentProvider::Refresh();
}

ExternalContentProvider::~ExternalContentProvider() = default;

void ExternalContentProvider::AddDirectory(VirtualDir directory) {
    if (directory != nullptr) {
        std::unique_lock lock(mutex);
        load_dirs.push_back(std::move(directory));
        ScanDirectory(load_dirs.back());
    }
}

void ExternalContentProvider::ClearDirectories() {
    decltype(load_dirs) old_dirs;
    decltype(entries) old_entries;
    decltype(versions) old_versions;
    decltype(multi_version_entries) old_multi;
    {
        std::unique_lock lock(mutex);
        old_dirs.swap(load_dirs);
        old_entries.swap(entries);
        old_versions.swap(versions);
        old_multi.swap(multi_version_entries);
    }
}

void ExternalContentProvider::Refresh() {
    std::unique_lock lock(mutex);
    entries.clear();
    versions.clear();
    multi_version_entries.clear();
    for (const auto& dir : load_dirs) {
        if (dir != nullptr) {
            ScanDirectory(dir);
        }
    }
}

void ExternalContentProvider::ScanDirectory(const VirtualDir& dir) {
    if (dir == nullptr) {
        return;
    }

    for (const auto& file : dir->GetFiles()) {
        const auto filename = file->GetName();
        const auto dot_pos = filename.find_last_of('.');

        if (dot_pos == std::string::npos) {
            continue;
        }

        const auto extension = Common::ToLower(filename.substr(dot_pos + 1));
        // .xcz is an XCI container, but its updates only work through the NSP/PFS0 path
        // (DecompressNCZ), not ProcessXCI. So route .xcz here on purpose.
        if (extension == "nsp" || extension == "nsz" || extension == "xcz") {
            ProcessNSP(file);
        } else if (extension == "xci") {
            ProcessXCI(file);
        }
    }

    for (const auto& subdir : dir->GetSubdirectories()) {
        ScanDirectory(subdir);
    }
}

void ExternalContentProvider::ProcessNSP(const VirtualFile& file) {
    const auto nsp = OpenExternalContainer(file, Loader::FileType::NSP);
    if (!nsp) {
        return;
    }

    LOG_DEBUG(Service_FS, "Processing NSP file: {}", file->GetName());
    AddExternalEntriesFromContainer(nsp, entries, versions, multi_version_entries);
}

void ExternalContentProvider::ProcessXCI(const VirtualFile& file) {
    const auto nsp = OpenExternalContainer(file, Loader::FileType::XCI);
    if (!nsp) {
        return;
    }

    AddExternalEntriesFromContainer(nsp, entries, versions, multi_version_entries);
}

bool ExternalContentProvider::HasEntry(u64 title_id, ContentRecordType type) const {
    return GetEntryRaw(title_id, type) != nullptr;
}

std::optional<u32> ExternalContentProvider::GetEntryVersion(u64 title_id) const {
    std::shared_lock lock(mutex);
    const auto it = versions.find(title_id);
    if (it != versions.end()) {
        return it->second;
    }
    return std::nullopt;
}

VirtualFile ExternalContentProvider::GetEntryUnparsed(u64 title_id, ContentRecordType type) const {
    return GetEntryRaw(title_id, type);
}

VirtualFile ExternalContentProvider::GetEntryRaw(u64 title_id, ContentRecordType type) const {
    std::shared_lock lock(mutex);
    // Try to find in AOC (DLC) entries
    {
        const auto it = entries.find({title_id, type, TitleType::AOC});
        if (it != entries.end()) {
            return it->second;
        }
    }

    // Try to find in Update entries
    {
        const auto it = entries.find({title_id, type, TitleType::Update});
        if (it != entries.end()) {
            return it->second;
        }
    }

    return nullptr;
}

std::unique_ptr<NCA> ExternalContentProvider::GetEntry(u64 title_id,
                                                        ContentRecordType type) const {
    const auto file = GetEntryRaw(title_id, type);
    if (file == nullptr) {
        return nullptr;
    }
    return std::make_unique<NCA>(file);
}

std::vector<ContentProviderEntry> ExternalContentProvider::ListEntriesFilter(
    std::optional<TitleType> title_type, std::optional<ContentRecordType> record_type,
    std::optional<u64> title_id) const {
    std::vector<ContentProviderEntry> out;
    {
        std::shared_lock lock(mutex);
        for (const auto& [key, file] : entries) {
            const auto& [e_title_id, e_content_type, e_title_type] = key;

            if ((title_type == std::nullopt || e_title_type == *title_type) &&
                (record_type == std::nullopt || e_content_type == *record_type) &&
                (title_id == std::nullopt || e_title_id == *title_id)) {
                out.emplace_back(ContentProviderEntry{e_title_id, e_content_type});
            }
        }
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<ExternalUpdateEntry> ExternalContentProvider::ListUpdateVersions(u64 title_id) const {
    std::vector<ExternalUpdateEntry> out;
    {
        std::shared_lock lock(mutex);
        for (const auto& entry : multi_version_entries) {
            if (entry.title_id == title_id) {
                out.push_back(entry);
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const ExternalUpdateEntry& a, const ExternalUpdateEntry& b) {
        return a.version > b.version;
    });

    return out;
}

VirtualFile ExternalContentProvider::GetEntryForVersion(u64 title_id, ContentRecordType type, u32 version) const {
    std::shared_lock lock(mutex);
    for (const auto& entry : multi_version_entries)
        if (entry.title_id == title_id && entry.version == version)
            if (auto const p = entry.files[size_t(type)])
                return p;
    return nullptr;
}

} // namespace FileSys
