// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/loader/nup.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <mutex>
#include <set>

#include "common/common_funcs.h"
#include "common/game_presets.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "core/loader/nso.h"

namespace Loader {

namespace {

using FileSys::NupContainer;

std::optional<NupContainer::ProgramSelection> FindJamboreeLauncher(
    NupContainer& nup, const NupContainer::ProgramSelection& selected,
    std::string_view& reject_reason) {
    constexpr u64 LauncherId = 0x0100965017338000ULL;
    constexpr auto LauncherBuild = Common::HexStringToArray<16>("a48358d03301b958fbf997bf3cb2dc86");
    const auto reject = [&reject_reason](std::string_view reason) {
        reject_reason = reason;
        return std::nullopt;
    };
    const auto base = nup.FindPackage(NupContainer::PackageKind::Base, LauncherId);
    if (!base) {
        return reject("no matching launcher package");
    }
    if (selected.program_id != Settings::MarioPartyJamboreeNx2ProgramId) {
        return reject("selected program is not Jamboree TV");
    }
    if (selected.embedded_program_path.empty() &&
        nup.GetPackages()[selected.package_index].title_id !=
            Settings::MarioPartyJamboreeNx2ProgramId) {
        return reject("selected package is not Jamboree TV");
    }
    const auto exefs = nup.GetExeFSDir(*base);
    const auto npdm = exefs ? exefs->GetFile("main.npdm") : nullptr;
    FileSys::ProgramMetadata metadata;
    if (!npdm || metadata.Load(npdm) != ResultStatus::Success || metadata.IsSwitch2() ||
        metadata.GetTitleID() != LauncherId) {
        return reject("launcher NPDM is not the verified Switch 1 launcher");
    }
    const auto main = exefs->GetFile("main");
    NSOHeader header{};
    if (!main || main->ReadObject(&header) != sizeof(header) ||
        header.magic != Common::MakeMagic('N', 'S', 'O', '0')) {
        return reject("launcher main is not an NSO");
    }
    if (!std::equal(LauncherBuild.begin(), LauncherBuild.end(), header.build_id.begin())) {
        return reject("launcher main build is not verified");
    }
    if (!nup.GetRomFSDir(*base)) {
        return reject("launcher RomFS is missing");
    }
    return NupContainer::ProgramSelection{*base, exefs, LauncherId};
}

// NACP stores 16 uncompressed language entries; map BCP-47 tags onto them.
struct LanguageSlot {
    std::string_view tag;
    std::size_t index;
};

constexpr std::array<LanguageSlot, 18> LanguageSlots{{
    {"en-us", 0},   {"en-gb", 1},  {"ja", 2},     {"fr", 3},     {"de", 4},
    {"es-419", 5},  {"es", 6},     {"it", 7},     {"nl", 8},     {"fr-ca", 9},
    {"pt", 10},     {"ru", 11},    {"ko", 12},    {"zh-hant", 13}, {"zh-hans", 14},
    {"pt-br", 15},  {"pl", 16},    {"th", 17},
}};

void CopyNameToEntry(FileSys::LanguageEntry& entry, std::string_view name) {
    const std::size_t length = std::min(name.size(), entry.application_name.size() - 1);
    std::memcpy(entry.application_name.data(), name.data(), length);
    entry.application_name[length] = '\0';
}

void CopyDeveloperToEntry(FileSys::LanguageEntry& entry, std::string_view developer) {
    const std::size_t length = std::min(developer.size(), entry.developer_name.size() - 1);
    std::memcpy(entry.developer_name.data(), developer.data(), length);
    entry.developer_name[length] = '\0';
}

std::unique_ptr<FileSys::NACP> BuildNacp(const NupContainer::PackageInfo& base,
                                       const std::string& version,
                                       const std::vector<u8>& raw_control) {
    if (!raw_control.empty()) {
        return std::make_unique<FileSys::NACP>(
            std::make_shared<FileSys::VectorVfsFile>(raw_control, "control.nacp"));
    }
    const std::string& effective_title =
        !base.title_name.empty() ? base.title_name : base.source_dump;
    if (effective_title.empty() && base.localized_titles.empty() && base.publisher.empty() &&
        version.empty()) {
        return nullptr;
    }
    auto nacp = std::make_unique<FileSys::NACP>();
    nacp->raw.supported_languages = static_cast<FileSys::SupportedLanguage>(0x3FFFF);

    for (const auto& [lang, name] : base.localized_titles) {
        for (const auto& slot : LanguageSlots) {
            // The uncompressed RawNACP only stores 16 entries; Polish/Thai exist
            // only in the compressed format, so they fall back to the default.
            if (slot.index < 16 && slot.tag == lang) {
                CopyNameToEntry(nacp->raw.language_entries.language_entries[slot.index], name);
            }
        }
    }
    // Slot 0 is en-us; an exact en-us localized title wins over the default title (SPEC 5.1).
    auto& english = nacp->raw.language_entries.language_entries[0];
    if (!effective_title.empty() && english.application_name[0] == '\0') {
        CopyNameToEntry(english, effective_title);
    }
    if (!base.publisher.empty()) {
        for (auto& entry : nacp->raw.language_entries.language_entries) {
            CopyDeveloperToEntry(entry, base.publisher);
        }
    }
    if (!version.empty()) {
        const std::size_t length = std::min(version.size(), nacp->raw.version_string.size() - 1);
        std::memcpy(nacp->raw.version_string.data(), version.data(), length);
        nacp->raw.version_string[length] = '\0';
    }
    nacp->raw.save_data_owner_id = base.title_id;

    nacp->language_entries.resize(16);
    std::memcpy(nacp->language_entries.data(), nacp->raw.language_entries.language_entries.data(),
                sizeof(nacp->raw.language_entries.language_entries));
    return nacp;
}

} // namespace

AppLoader_NUP::AppLoader_NUP(FileSys::VirtualFile file_, std::optional<std::size_t> launch_index)
    : AppLoader(std::move(file_)), nup(std::make_unique<NupContainer>(file)) {
    if (nup->GetStatus() != ResultStatus::Success) {
        return;
    }

    const auto base_index = nup->FindBasePackage();
    const auto update_index = nup->FindEnabledUpdatePackage();
    boot_update_package = update_index;
    auto selected = nup->SelectProgram(boot_update_package);
    if (!selected) {
        LOG_ERROR(Loader, "NUP container has no package with a usable ExeFS");
        return;
    }

    const auto& packages = nup->GetPackages();
    switch2_program_id = FileSys::ProgramMetadata::ReadSwitch2ProgramId(selected->exefs);
    if (launch_index == 0 && switch2_program_id == Settings::MarioPartyJamboreeNx2ProgramId) {
        const bool selected_from_update =
            update_index && selected->package_index == *update_index;
        const bool update_matches = !update_index || selected_from_update ||
                                    packages[*update_index].title_id == *switch2_program_id;
        if (update_matches) {
            std::string_view reject_reason;
            if (auto launcher = FindJamboreeLauncher(*nup, *selected, reject_reason)) {
                selected = std::move(launcher);
                switch2_program_id.reset();
                jamboree_launcher = true;
            } else {
                LOG_INFO(Loader,
                         "Jamboree TV selected; keeping it instead of the pipe launcher: {}",
                         reject_reason);
            }
        } else {
            LOG_INFO(Loader,
                     "Jamboree TV selected; keeping it instead of the pipe launcher: enabled "
                     "update belongs to another program");
        }
    }
    const bool boot_is_base = packages[selected->package_index].kind == NupContainer::PackageKind::Base;
    if (boot_is_base) {
        boot_base_package = selected->package_index;
    } else if (const auto matching_base =
                   nup->FindPackage(NupContainer::PackageKind::Base, selected->program_id)) {
        boot_base_package = *matching_base;
    } else {
        boot_base_package = base_index;
    }

    const auto program_index = boot_is_base
                                   ? selected->package_index
                                   : (base_index && nup->GetExeFSDir(*base_index) != nullptr
                                          ? *base_index
                                          : selected->package_index);
    const auto& program = packages[program_index];
    base_title_id = selected->program_id;
    boot_program_package = selected->package_index;
    embedded_program_path = selected->embedded_program_path;

    const auto* raw_control = &program.nacp;
    NupContainer::PackageInfo meta;
    meta.title_id = program.title_id;
    meta.title_name = program.title_name;
    meta.localized_titles = program.localized_titles;
    meta.source_dump = program.source_dump;
    meta.publisher = program.publisher;
    meta.icon = program.icon;
    meta.localized_icons = program.localized_icons;
    if (base_index && *base_index != program_index) {
        const auto& base = nup->GetPackages()[*base_index];
        if (raw_control->empty()) {
            raw_control = &base.nacp;
        }
        if (!base.title_name.empty()) {
            meta.title_name = base.title_name;
        }
        if (!base.localized_titles.empty()) {
            meta.localized_titles = base.localized_titles;
        }
        if (!base.source_dump.empty()) {
            meta.source_dump = base.source_dump;
        }
        if (!base.publisher.empty()) {
            meta.publisher = base.publisher;
        }
        if (!base.icon.empty() || !base.localized_icons.empty()) {
            meta.icon = base.icon;
            meta.localized_icons = base.localized_icons;
        }
    }
    display_title = meta.title_name;
    for (const auto& [lang, name] : meta.localized_titles) {
        if (lang == "en-us" && !name.empty()) {
            display_title = name;
        }
    }
    const auto exefs = selected->exefs;
    secondary_loader = std::make_unique<AppLoader_DeconstructedRomDirectory>(exefs, true, false);
    has_program = true;

    if (update_index) {
        const auto& update = nup->GetPackages()[*update_index];
        if (update.title_id == program.title_id && !update.nacp.empty()) {
            raw_control = &update.nacp;
        }
        display_version = update.DisplayVersion();
    } else {
        display_version = program.DisplayVersion();
    }
    nacp_file = BuildNacp(meta, display_version, *raw_control);
    display_publisher = std::move(meta.publisher);
    if (!meta.icon.empty()) {
        icon_file = std::make_shared<FileSys::VectorVfsFile>(meta.icon, "icon.dat");
    } else {
        for (const auto& [lang, icon] : meta.localized_icons) {
            if (lang == "en-us") {
                icon_file = std::make_shared<FileSys::VectorVfsFile>(icon, "icon_" + lang + ".dat");
            }
        }
        if (icon_file == nullptr && !meta.localized_icons.empty()) {
            icon_file = std::make_shared<FileSys::VectorVfsFile>(
                meta.localized_icons.front().second, "icon.dat");
        }
    }
    if (icon_file == nullptr) {
        // Once per title: the game list opens a container more than once.
        static std::mutex logged_mutex;
        static std::set<u64> logged;
        std::scoped_lock lock{logged_mutex};
        if (logged.insert(base_title_id).second) {
            LOG_WARNING(Loader,
                        "NUP container for {:016X} carries no icon in its metadata (package {}{})",
                        base_title_id, program_index,
                        base_index && *base_index != program_index ? " and its base" : "");
        }
    }
}

AppLoader_NUP::~AppLoader_NUP() = default;

FileType AppLoader_NUP::IdentifyType(const FileSys::VirtualFile& nup_file) {
    return FileSys::NupContainer::IsNupFile(nup_file) ? FileType::NUP : FileType::Error;
}

AppLoader::LoadResult AppLoader_NUP::Load(Kernel::KProcess& process, Core::System& system) {
    if (is_loaded) {
        return {ResultStatus::ErrorAlreadyLoaded, {}};
    }
    if (nup->GetStatus() != ResultStatus::Success) {
        return {nup->GetStatus(), {}};
    }
    if (!has_program || secondary_loader == nullptr) {
        return {ResultStatus::ErrorNUPNoBasePackage, {}};
    }
    if (const auto best = nup->FindBestUpdatePackage(); best != boot_update_package) {
        const auto& packages = nup->GetPackages();
        LOG_INFO(Loader, "NUP update v{} is switched off in Add-Ons; booting {}",
                 packages[*best].version,
                 boot_update_package
                     ? fmt::format("update v{}", packages[*boot_update_package].version)
                     : std::string{"the base"});
    }

    const auto result = secondary_loader->Load(process, system);
    if (result.first != ResultStatus::Success) {
        return result;
    }

    system.GetFileSystemController().RegisterProcess(
        process.GetProcessId(), base_title_id,
        std::make_shared<FileSys::RomFSFactory>(*this, system.GetContentProvider(),
                                                system.GetFileSystemController()));

    // The frontend owns this provider, as for NX archives; aoc lists its add-ons and fsp opens
    // them from it.
    if (const auto slot = system.GetContentProviderUnion().GetSlotProvider(
            FileSys::ContentProviderUnionSlot::FrontendManual)) {
        RegisterContent(*const_cast<FileSys::ManualContentProvider*>(
            static_cast<const FileSys::ManualContentProvider*>(slot.get())));
    }

    is_loaded = true;
    return result;
}

void AppLoader_NUP::RegisterContent(FileSys::ManualContentProvider& provider) const {
    const auto& packages = nup->GetPackages();
    const auto addon_count = std::ranges::count(packages, NupContainer::PackageKind::Addon,
                                                &NupContainer::PackageInfo::kind);
    if (addon_count == 0) {
        return;
    }
    if (provider.AddEntriesFromContainer(file, true, base_title_id)) {
        LOG_INFO(Loader, "NUP add-on content registered for {:016X}", base_title_id);
    } else {
        LOG_WARNING(Loader, "NUP container has {} add-on package(s), none usable by {:016X}",
                    addon_count, base_title_id);
    }
}

ResultStatus AppLoader_NUP::VerifyIntegrity(
    std::function<bool(size_t, size_t)> progress_callback) {
    if (nup->GetStatus() != ResultStatus::Success) {
        return nup->GetStatus();
    }
    return nup->VerifyIntegrity(std::move(progress_callback));
}

ResultStatus AppLoader_NUP::ReadRomFS(FileSys::VirtualFile& out_file) {
    auto base_romfs =
        boot_base_package ? nup->GetRomFSDir(*boot_base_package) : FileSys::VirtualDir{};
    auto update_index = boot_update_package;
    if (update_index && boot_base_package && *update_index != boot_program_package) {
        const auto& packages = nup->GetPackages();
        const u64 update_tid = packages[*update_index].title_id;
        if (update_tid != base_title_id &&
            (jamboree_launcher ||
             std::ranges::any_of(packages, [update_tid](const auto& package) {
                 return package.kind == NupContainer::PackageKind::Base &&
                        package.title_id == update_tid;
             }))) {
            update_index.reset();
        }
    }
    const auto update_romfs =
        update_index ? nup->GetRomFSDir(*update_index) : FileSys::VirtualDir{};
    if (base_romfs && update_romfs && *update_index == boot_program_package &&
        switch2_program_id == base_title_id) {
        const u64 switch1_base = nup->GetPackages()[*boot_base_package].title_id;
        // A Switch 2 program in its Switch 1 base's slot has a whole RomFS of its own. Files that
        // only the base has are the Switch 1 program's: Unreal would mount its paks too. Older
        // conversions to NUP left out what the update shares with the base, so those stay layered.
        if (switch1_base != base_title_id &&
            switch1_base == FileSys::GetSwitch1ApplicationID(base_title_id) &&
            !nup->HoldsChangesOnly(*update_index, *boot_base_package)) {
            LOG_INFO(Loader, "NUP update RomFS replaces the Switch 1 base's for {:016X}",
                     base_title_id);
            base_romfs = nullptr;
        }
    }
    // A standalone update carries the complete merged tree; a base+update pair
    // overlays the update onto the base (SPEC §4.1.4).
    const auto native_romfs =
        embedded_program_path.empty()
            ? FileSys::VirtualDir{}
            : nup->GetPackageSubdirectory(boot_program_package,
                                          fmt::format("{}/romfs", embedded_program_path));
    auto merged = FileSys::NupContainer::MergeShadowDirs(base_romfs, update_romfs);
    const auto dlc_disabled = [](u64 id) {
        const auto& disabled = Settings::values.disabled_addons;
        const auto it = disabled.find(id);
        return it != disabled.end() && std::ranges::find(it->second, "DLC") != it->second.end();
    };
    const auto upgrade_program_id = switch2_program_id.value_or(0);
    if (upgrade_program_id != 0 && !dlc_disabled(base_title_id) &&
        !dlc_disabled(upgrade_program_id) &&
        !dlc_disabled(FileSys::GetBaseTitleID(upgrade_program_id))) {
        if (const auto pack = nup->FindUpgradePack(upgrade_program_id)) {
            merged = FileSys::NupContainer::MergeShadowDirs(merged, nup->GetRomFSDir(*pack));
            LOG_INFO(Loader, "NUP upgrade pack {:016X} included in the program RomFS",
                     nup->GetPackages()[*pack].title_id);
        }
    }
    merged = NupContainer::MergeShadowDirs(merged, native_romfs);
    if (merged == nullptr) {
        return ResultStatus::ErrorNoRomFS;
    }
    out_file = FileSys::CreateRomFS(merged);
    if (out_file == nullptr) {
        return ResultStatus::ErrorNoRomFS;
    }
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadProgramRomFS(
    std::unordered_map<u64, FileSys::VirtualFile>& out_files) {
    if (!has_program) {
        return ResultStatus::ErrorNotInitialized;
    }

    const u64 app_base = FileSys::GetBaseTitleID(base_title_id);
    const u64 switch1_base = FileSys::GetSwitch1ApplicationID(app_base);
    const auto& packages = nup->GetPackages();

    for (std::size_t i = 0; i < packages.size(); ++i) {
        if (i == boot_program_package || (boot_base_package && i == *boot_base_package)) {
            continue;
        }
        const auto& pkg = packages[i];
        if (pkg.kind != NupContainer::PackageKind::Base) {
            continue;
        }
        const u64 pkg_base = FileSys::GetBaseTitleID(pkg.title_id);
        if (pkg_base != app_base && pkg_base != switch1_base) {
            continue;
        }
        const u64 program_offset = pkg.title_id - pkg_base;
        if (program_offset > 0xFF) {
            continue;
        }
        const u64 mapped_title_id =
            FileSys::GetBaseTitleIDWithProgramIndex(base_title_id, program_offset);
        if (mapped_title_id == base_title_id || out_files.contains(mapped_title_id)) {
            continue;
        }

        auto romfs_dir = nup->GetRomFSDir(i);
        std::optional<std::size_t> sibling_update;
        for (std::size_t u = 0; u < packages.size(); ++u) {
            if (u == boot_program_package ||
                packages[u].kind != NupContainer::PackageKind::Update) {
                continue;
            }
            if (packages[u].title_id != pkg.title_id && packages[u].title_id != mapped_title_id) {
                continue;
            }
            if (!sibling_update || packages[u].version > packages[*sibling_update].version) {
                sibling_update = u;
            }
        }
        if (sibling_update) {
            romfs_dir = NupContainer::MergeShadowDirs(romfs_dir, nup->GetRomFSDir(*sibling_update));
        }
        if (romfs_dir == nullptr) {
            continue;
        }
        if (auto romfs = FileSys::CreateRomFS(romfs_dir)) {
            out_files.emplace(mapped_title_id, std::move(romfs));
        }
    }

    return out_files.empty() ? ResultStatus::ErrorNoRomFS : ResultStatus::Success;
}

bool AppLoader_NUP::IsRomFSUpdatable() const {
    // The update is already merged into the exposed RomFS.
    return false;
}

std::optional<u64> AppLoader_NUP::ReadSwitch2ProgramId(u64) const {
    return switch2_program_id;
}

ResultStatus AppLoader_NUP::ReadProgramId(u64& out_program_id) {
    if (!has_program) {
        return ResultStatus::ErrorNotInitialized;
    }
    out_program_id = base_title_id;
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadProgramIds(std::vector<u64>& out_program_ids) {
    if (!has_program) {
        return ResultStatus::ErrorNotInitialized;
    }
    out_program_ids.push_back(base_title_id);
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadIcon(std::vector<u8>& buffer) {
    if (icon_file == nullptr) {
        return ResultStatus::ErrorNoIcon;
    }
    buffer = icon_file->ReadAllBytes();
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadTitle(std::string& title) {
    if (!display_title.empty()) {
        title = display_title;
        return ResultStatus::Success;
    }
    if (nacp_file == nullptr) {
        return ResultStatus::ErrorNoControl;
    }
    title = nacp_file->GetApplicationName();
    if (title.empty()) {
        return ResultStatus::ErrorNoControl;
    }
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadControlData(FileSys::NACP& control) {
    if (nacp_file == nullptr) {
        return ResultStatus::ErrorNoControl;
    }
    control = *nacp_file;
    return ResultStatus::Success;
}

ResultStatus AppLoader_NUP::ReadDeveloper(std::string& developer) {
    if (!display_publisher.empty()) {
        developer = display_publisher;
        return ResultStatus::Success;
    }
    return AppLoader::ReadDeveloper(developer);
}

ResultStatus AppLoader_NUP::ReadDisplayVersion(std::string& version) {
    if (!display_version.empty()) {
        version = display_version;
        return ResultStatus::Success;
    }
    return AppLoader::ReadDisplayVersion(version);
}

ResultStatus AppLoader_NUP::ReadNSOModules(Modules& modules) {
    if (secondary_loader == nullptr) {
        return ResultStatus::ErrorNotInitialized;
    }
    return secondary_loader->ReadNSOModules(modules);
}

ResultStatus AppLoader_NUP::ReadMainBuildId(Core::System& system,
                                            std::array<u8, 0x20>& build_id) {
    if (secondary_loader == nullptr) {
        return ResultStatus::ErrorNotInitialized;
    }
    return secondary_loader->ReadMainBuildId(system, build_id);
}

std::optional<std::string> AppLoader_NUP::ReadContainerUpdateVersion() const {
    if (!has_program || !boot_update_package) {
        return std::nullopt;
    }
    return display_version;
}

std::vector<AppLoader_NUP::ContainerUpdate> AppLoader_NUP::ReadContainerUpdates() const {
    std::vector<ContainerUpdate> updates;
    if (!has_program) {
        return updates;
    }
    for (const auto& package : nup->GetPackages()) {
        if (package.kind == NupContainer::PackageKind::Update) {
            updates.push_back({package.version, package.DisplayVersion()});
        }
    }
    // Updates of one version share an Add-Ons key, and the first of them is the one that boots.
    std::ranges::stable_sort(updates, std::ranges::greater{}, &ContainerUpdate::version);
    const auto repeated = std::ranges::unique(updates, {}, &ContainerUpdate::version);
    updates.erase(repeated.begin(), repeated.end());
    return updates;
}

std::optional<u64> AppLoader_NUP::ReadContainerUpdateSettingsId() const {
    return has_program ? nup->UpdateSettingsTitleId() : std::nullopt;
}

} // namespace Loader
