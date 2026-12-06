// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <iterator>
#include <memory>
#include <utility>

#include <fmt/format.h>

#include <QDesktopServices>
#include <QHash>
#include <QHeaderView>
#include <QInputDialog>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QStandardPaths>
#include <QString>
#include <QStyle>
#include <QTimer>
#include <QTreeView>

#include <QStringList>

#include "common/common_types.h"
#include "configuration/addon/mod_select_dialog.h"
#include "core/core.h"
#include "core/file_sys/patch_manager.h"
#include "core/loader/loader.h"
#include "core/loader/nup.h"
#include "frontend_common/mod_manager.h"
#include "qt_common/abstract/frontend.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/util/mod.h"
#include "ui_configure_per_game_addons.h"
#include "lichii/configuration/configure_input.h"
#include "lichii/configuration/configure_per_game_addons.h"

ConfigurePerGameAddons::ConfigurePerGameAddons(Core::System& system_, QWidget* parent)
    : QWidget(parent), ui{std::make_unique<Ui::ConfigurePerGameAddons>()}, system{system_} {
    ui->setupUi(this);

    layout = new QVBoxLayout;
    tree_view = new QTreeView;
    item_model = new QStandardItemModel(tree_view);
    tree_view->setModel(item_model);
    tree_view->setAlternatingRowColors(true);
    tree_view->setSelectionMode(QHeaderView::ExtendedSelection);
    tree_view->setSelectionBehavior(QHeaderView::SelectRows);
    tree_view->setVerticalScrollMode(QHeaderView::ScrollPerPixel);
    tree_view->setHorizontalScrollMode(QHeaderView::ScrollPerPixel);
    tree_view->setSortingEnabled(true);
    tree_view->setEditTriggers(QHeaderView::NoEditTriggers);
    tree_view->setUniformRowHeights(true);
    tree_view->setContextMenuPolicy(Qt::CustomContextMenu);

    item_model->insertColumns(0, 2);
    item_model->setHeaderData(0, Qt::Horizontal, tr("Patch Name"));
    item_model->setHeaderData(1, Qt::Horizontal, tr("Version"));

    tree_view->header()->setStretchLastSection(false);
    tree_view->header()->setSectionResizeMode(0, QHeaderView::ResizeMode::Stretch);
    tree_view->header()->setMinimumSectionSize(150);

    // We must register all custom types with the Qt Automoc system so that we are able to use it
    // with signals/slots. In this case, QList falls under the umbrella of custom types.
    qRegisterMetaType<QList<QStandardItem*>>("QList<QStandardItem*>");

    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(tree_view);

    ui->scrollArea->setLayout(layout);

    ui->scrollArea->setEnabled(!system.IsPoweredOn());
    const bool editable = !system.IsPoweredOn();
    ui->mod_set_combo->setEnabled(editable);
    ui->save_mod_set->setEnabled(editable);
    ui->delete_mod_set->setEnabled(false);

    connect(item_model, &QStandardItemModel::itemChanged, this,
            &ConfigurePerGameAddons::OnItemChanged);

    connect(ui->mod_set_combo, &QComboBox::activated, this,
            &ConfigurePerGameAddons::OnModSetSelected);
    connect(ui->save_mod_set, &QAbstractButton::clicked, this,
            &ConfigurePerGameAddons::OnSaveModSet);
    connect(ui->delete_mod_set, &QAbstractButton::clicked, this,
            &ConfigurePerGameAddons::OnDeleteModSet);

    connect(ui->folder, &QAbstractButton::clicked, this, &ConfigurePerGameAddons::InstallModFolder);
    connect(ui->zip, &QAbstractButton::clicked, this, &ConfigurePerGameAddons::InstallModZip);
    connect(ui->browse_mods, &QAbstractButton::clicked, this,
            &ConfigurePerGameAddons::BrowseModsRequested);

    connect(tree_view, &QTreeView::customContextMenuRequested, this,
            &ConfigurePerGameAddons::showContextMenu);
}

ConfigurePerGameAddons::~ConfigurePerGameAddons() = default;

void ConfigurePerGameAddons::OnItemChanged(QStandardItem* item) {
    if (applying_mod_set) {
        return;
    }
    if (update_items.size() > 1 && item->checkState() == Qt::Checked) {
        auto it = std::find(update_items.begin(), update_items.end(), item);
        if (it != update_items.end()) {
            for (auto* update_item : update_items) {
                if (update_item != item && update_item->checkState() == Qt::Checked) {
                    disconnect(item_model, &QStandardItemModel::itemChanged, this,
                               &ConfigurePerGameAddons::OnItemChanged);
                    update_item->setCheckState(Qt::Unchecked);
                    connect(item_model, &QStandardItemModel::itemChanged, this,
                            &ConfigurePerGameAddons::OnItemChanged);
                }
            }
        }
    }
    applying_mod_set = false;
    RefreshModSetControls();
}

QComboBox* ConfigurePerGameAddons::ModSetComboBox() const {
    return ui->mod_set_combo;
}

QAbstractButton* ConfigurePerGameAddons::SaveModSetButton() const {
    return ui->save_mod_set;
}

QAbstractButton* ConfigurePerGameAddons::DeleteModSetButton() const {
    return ui->delete_mod_set;
}

QString ConfigurePerGameAddons::AddonKey(const QStandardItem& item) {
    const auto version = item.data(NUMERIC_VERSION);
    if (version.isValid() &&
        item.data(PATCH_TYPE).toInt() == static_cast<int>(FileSys::PatchType::Update)) {
        return QStringLiteral("Update@%1").arg(version.toUInt());
    }
    return item.text();
}

std::vector<std::string> ConfigurePerGameAddons::CurrentStoredDisabledAddons() const {
    std::vector<std::string> disabled_addons;
    for (const auto& item : list_items) {
        if (item.front()->checkState() == Qt::Unchecked) {
            disabled_addons.push_back(AddonKey(*item.front()).toStdString());
        }
    }
    return Common::NormalizeDisabledAddons(
        FileSys::StoredDisabledAddons(title_id, std::move(disabled_addons)));
}

std::vector<std::string> ConfigurePerGameAddons::KnownStoredAddonKeys() const {
    std::vector<std::string> keys;
    keys.reserve(list_items.size() * 2);
    for (const auto& row : list_items) {
        auto* const item = row.front();
        const std::string key = AddonKey(*item).toStdString();
        keys.push_back(key);
        if (item->data(OFF_BY_DEFAULT).toBool()) {
            keys.push_back(FileSys::EnabledAddonKey(key));
        }
    }
    return keys;
}

void ConfigurePerGameAddons::RefreshModSetControls(std::string_view preferred_name) {
    const std::string active_name =
        preferred_name.empty() && ui->mod_set_combo->currentIndex() > 0
            ? ui->mod_set_combo->currentText().toStdString()
            : std::string{preferred_name};
    ui->mod_set_combo->clear();
    ui->mod_set_combo->addItem(tr("Custom"));
    for (const auto& set : pending_mod_sets) {
        ui->mod_set_combo->addItem(QString::fromStdString(set.name));
    }

    const auto current = CurrentStoredDisabledAddons();
    const auto known_keys = KnownStoredAddonKeys();
    std::optional<std::size_t> match;
    if (const auto preferred = Common::FindModSetByName(pending_mod_sets, active_name);
        preferred &&
        Common::FilterDisabledAddonsForKeys(pending_mod_sets[*preferred].disabled_addons,
                                            known_keys) == current) {
        match = preferred;
    } else {
        match = Common::FindMatchingModSetForKeys(pending_mod_sets, current, known_keys);
    }
    ui->mod_set_combo->setCurrentIndex(match ? static_cast<int>(*match) + 1 : 0);

    const bool editable = title_id != 0 && !system.IsPoweredOn();
    ui->mod_set_combo->setEnabled(editable);
    ui->save_mod_set->setEnabled(editable);
    ui->delete_mod_set->setEnabled(editable && match.has_value());
}

void ConfigurePerGameAddons::OnModSetSelected(int index) {
    if (index <= 0) {
        RefreshModSetControls();
        return;
    }
    const auto set_index = static_cast<std::size_t>(index - 1);
    if (set_index >= pending_mod_sets.size()) {
        return;
    }

    const auto& set = pending_mod_sets[set_index];
    applying_mod_set = true;
    bool has_enabled_update = false;
    for (const auto& row : list_items) {
        auto* const item = row.front();
        const std::string key = AddonKey(*item).toStdString();
        const bool off_by_default = item->data(OFF_BY_DEFAULT).toBool();
        const std::string enabled_key =
            off_by_default ? FileSys::EnabledAddonKey(key) : std::string{};
        bool should_enable =
            Common::IsAddonEnabledInSet(set.disabled_addons, key, off_by_default, enabled_key);
        if (item->data(PATCH_TYPE).toInt() == static_cast<int>(FileSys::PatchType::Update)) {
            if (should_enable) {
                if (has_enabled_update) {
                    should_enable = false;
                } else {
                    has_enabled_update = true;
                }
            }
        }
        item->setCheckState(should_enable ? Qt::Checked : Qt::Unchecked);
    }
    applying_mod_set = false;
    tree_view->viewport()->update();
    RefreshModSetControls(set.name);
}

void ConfigurePerGameAddons::OnSaveModSet() {
    if (title_id == 0) {
        return;
    }
    const QString initial =
        ui->mod_set_combo->currentIndex() > 0 ? ui->mod_set_combo->currentText() : QString{};
    bool ok = false;
    const QString raw = QInputDialog::getText(this, tr("Save Mod Set"), tr("Mod set name:"),
                                              QLineEdit::Normal, initial, &ok);
    if (!ok) {
        return;
    }
    const std::string saved_name = Common::TrimModSetName(raw.toStdString());
    if (!Common::UpsertModSet(pending_mod_sets, saved_name, CurrentStoredDisabledAddons())) {
        QMessageBox::warning(this, tr("Save Mod Set"), tr("Please enter a non-empty mod set name."));
        return;
    }
    RefreshModSetControls(saved_name);
}

void ConfigurePerGameAddons::OnDeleteModSet() {
    const int index = ui->mod_set_combo->currentIndex();
    if (index <= 0) {
        return;
    }
    Common::DeleteModSet(pending_mod_sets, ui->mod_set_combo->currentText().toStdString());
    RefreshModSetControls();
}

void ConfigurePerGameAddons::ApplyConfiguration() {
    std::vector<std::string> disabled_addons = CurrentStoredDisabledAddons();

    auto& stored = Settings::values.disabled_addons;
    const auto previous = stored.find(title_id);
    if (!show_installed_updates && previous != stored.end()) {
        // Checkable container update rows own their Update@<version> keys, and a stored Update
        // once one of them is switched back on.
        const auto own = [this](std::string_view key) {
            return std::ranges::any_of(container_update_versions, [key](u32 version) {
                return key == fmt::format("Update@{}", version);
            });
        };
        const bool keep_update =
            container_update_versions.empty() ||
            (std::ranges::find(previous->second, "Update") != previous->second.end() &&
             std::ranges::count_if(disabled_addons, own) ==
                 std::ssize(container_update_versions));
        if (keep_update) {
            std::erase_if(disabled_addons, own);
        }
        std::ranges::copy_if(previous->second, std::back_inserter(disabled_addons),
                             [&](std::string_view key) {
                                 if (key == "Update (NAND)" || key == "Update (SDMC)") {
                                     return true;
                                 }
                                 if (keep_update) {
                                     return key == "Update" || key.starts_with("Update@");
                                 }
                                 return key.starts_with("Update@") && !own(key);
                             });
    }
    std::ranges::sort(disabled_addons);
    disabled_addons.erase(std::unique(disabled_addons.begin(), disabled_addons.end()),
                          disabled_addons.end());
    if (previous == stored.end() ? !disabled_addons.empty()
                                 : previous->second != disabled_addons) {
        if (disabled_addons.empty()) {
            stored.erase(previous);
        } else {
            stored[title_id] = std::move(disabled_addons);
        }
        UISettings::values.is_game_list_reload_pending = true;
    }
    if (mod_sets_loaded && title_id != 0) {
        if (pending_mod_sets.empty()) {
            Settings::values.mod_sets.erase(title_id);
        } else {
            Settings::values.mod_sets[title_id] = pending_mod_sets;
        }
    }
    const QSignalBlocker block(item_model);
    for (const auto& row : list_items) {
        auto* const item = row.front();
        item->setData(static_cast<int>(item->checkState()), LOADED_CHECK_STATE);
    }
}

void ConfigurePerGameAddons::LoadFromFile(FileSys::VirtualFile file_) {
    SetFile(std::move(file_));
    LoadConfiguration();
}

void ConfigurePerGameAddons::SetFile(FileSys::VirtualFile file_) {
    file = std::move(file_);
}

void ConfigurePerGameAddons::SetTitleId(u64 id) {
    if (title_id != id) {
        title_id = id;
        mod_sets_loaded = false;
        pending_mod_sets.clear();
    }
    ui->browse_mods->setEnabled(id != 0 && !system.IsPoweredOn());
    RefreshModSetControls();
}

void ConfigurePerGameAddons::ReloadAfterModStore(const QSet<QString>& store_toggled) {
    QHash<QString, Qt::CheckState> pending;
    for (const auto& row : list_items) {
        const auto& item = *row.front();
        if (item.checkState() != item.data(LOADED_CHECK_STATE).toInt()) {
            const auto key = AddonKey(item);
            if (!store_toggled.contains(key)) {
                pending.insert(key, item.checkState());
            }
        }
    }

    LoadConfiguration();
    for (const auto& row : list_items) {
        auto* const item = row.front();
        const auto it = pending.constFind(AddonKey(*item));
        if (it != pending.cend()) {
            item->setCheckState(*it);
        }
    }
}

void ConfigurePerGameAddons::InstallMods(const QStringList& mods, const QString& name) {
    QStringList failed;
    for (const auto& mod : mods) {
        if (FrontendCommon::InstallMod(std::filesystem::path{mod.toStdU16String()}, title_id,
                                       name.toStdString()) ==
            FrontendCommon::Failed) {
            failed << (name.isEmpty() ? QFileInfo(mod).baseName() : name);
        }
    }

    if (failed.empty()) {
        QtCommon::Frontend::Success(tr("Mod Install Succeeded"),
                                    tr("Successfully installed all mods."));

        item_model->removeRows(0, item_model->rowCount());
        list_items.clear();
        LoadConfiguration();

        UISettings::values.is_game_list_reload_pending.exchange(true);
    } else {
        QtCommon::Frontend::Critical(
            tr("Mod Install Failed"),
            tr("Failed to install the following mods:\n\t%1\nCheck the log for details.")
                .arg(failed.join(QStringLiteral("\n\t"))));
    }
}

void ConfigurePerGameAddons::InstallModPath(const QString& path, const QString& fallbackName) {
    QString name;
    const auto mods = QtCommon::Mod::GetModFolders(path, fallbackName, name);

    if (mods.size() > 1) {
        ModSelectDialog* dialog = new ModSelectDialog(mods, this);
        connect(dialog, &ModSelectDialog::modsSelected, this,
                [this](const QStringList& selected) { InstallMods(selected); });
        dialog->ShowWithControllerFocus();
    } else if (!mods.empty()) {
        InstallMods(mods, name);
    }
}

void ConfigurePerGameAddons::InstallModFolder() {
    const auto path = QtCommon::Frontend::GetExistingDirectory(
        tr("Mod Folder"), QStandardPaths::writableLocation(QStandardPaths::DownloadLocation));
    if (path.isEmpty()) {
        return;
    }

    InstallModPath(path);
}

void ConfigurePerGameAddons::InstallModZip() {
    // TODO(crueter): use GetOpenFileName to allow select multiple ZIPs
    const auto path = QtCommon::Frontend::GetOpenFileName(
        tr("Zipped Mod Location"),
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation),
        tr("Zipped Archives (*.zip)"));
    if (path.isEmpty()) {
        return;
    }

    const QString extracted = QtCommon::Mod::ExtractMod(path);
    if (!extracted.isEmpty())
        InstallModPath(extracted, QFileInfo(path).baseName());
}

void ConfigurePerGameAddons::AddonDeleteRequested(QList<QModelIndex> selected) {
    QList<QModelIndex> filtered;
    for (const QModelIndex& index : selected) {
        if (!index.data(PATCH_LOCATION).toString().isEmpty())
            filtered << index;
    }

    if (filtered.empty()) {
        QtCommon::Frontend::Critical(tr("Invalid Selection"),
                                     tr("Only mods, cheats, and patches can be deleted.\nTo delete "
                                        "NAND-installed updates, right-click the game in the game "
                                        "list and click Remove -> Remove Installed Update."));
        return;
    }

    QStringList lines{tr("You are about to delete the following installed mods:\n").trimmed()};
    for (const QModelIndex& index : filtered) {
        lines << index.data().toString();
    }
    lines << tr("\nOnce deleted, these can NOT be recovered. Are you 100% sure "
                "you want to delete them?")
                 .trimmed();

    QString text;
    for (const auto& line : lines) {
        text += QStringLiteral("<p style=\"margin-top:%1px; margin-bottom:0\">%2</p>")
                    .arg(text.isEmpty() ? 0 : 7)
                    .arg(line.toHtmlEscaped());
    }
    QMessageBox prompt(QMessageBox::Warning, tr("Delete add-on(s)?"), text,
                       QMessageBox::Yes | QMessageBox::No, this);
    prompt.setTextFormat(Qt::RichText);
    auto* yes = prompt.button(QMessageBox::Yes);
    yes->setProperty("kind", QStringLiteral("destructive"));
    yes->style()->unpolish(yes);
    yes->style()->polish(yes);
    if (prompt.exec() != QMessageBox::Yes)
        return;

    QStringList failed;
    for (const QModelIndex& index : filtered) {
        std::error_code ec;
        std::filesystem::remove_all(index.data(PATCH_LOCATION).toString().toStdString(), ec);
        if (ec)
            failed << index.data().toString();
    }

    if (!failed.empty()) {
        QtCommon::Frontend::Warning(
            tr("Some add-ons could not be deleted"),
            tr("Failed to delete the following add-ons:\n%1\n\nCheck that no other program is "
               "using them and try again.")
                .arg(failed.join(QStringLiteral("\n"))));
        item_model->removeRows(0, item_model->rowCount());
        list_items.clear();
        LoadConfiguration();
        UISettings::values.is_game_list_reload_pending.exchange(true);
        return;
    }

    QtCommon::Frontend::Success(tr("Successfully deleted"),
                                tr("Successfully deleted all selected mods."));

    item_model->removeRows(0, item_model->rowCount());
    list_items.clear();
    LoadConfiguration();

    UISettings::values.is_game_list_reload_pending.exchange(true);
}

void ConfigurePerGameAddons::showContextMenu(const QPoint& pos) {
    const QModelIndex index = tree_view->indexAt(pos);
    auto selected = tree_view->selectionModel()->selectedRows();
    if (index.isValid() && selected.empty()) {
        QModelIndex idx = item_model->index(index.row(), 0);
        if (idx.isValid())
            selected << idx;
    }

    if (selected.empty())
        return;

    QMenu menu(this);

    QAction* remove = menu.addAction(tr("&Delete"));
    remove->setEnabled(std::any_of(selected.cbegin(), selected.cend(), [](const auto& row) {
        return !row.data(PATCH_LOCATION).toString().isEmpty();
    }));
    connect(remove, &QAction::triggered, this,
            [this, selected]() { AddonDeleteRequested(selected); });

    if (selected.length() == 1) {
        auto loc = selected.at(0).data(PATCH_LOCATION).toString();
        if (QFileInfo::exists(loc)) {
            QAction* open = menu.addAction(tr("&Open in File Manager"));
            connect(open, &QAction::triggered, this,
                    [selected, loc]() { QDesktopServices::openUrl(QUrl::fromLocalFile(loc)); });
        }
    }

    menu.exec(tree_view->viewport()->mapToGlobal(pos));
}

void ConfigurePerGameAddons::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigurePerGameAddons::RetranslateUI() {
    ui->retranslateUi(this);
    RefreshModSetControls();
}

void ConfigurePerGameAddons::LoadConfiguration() {
    if (file == nullptr) {
        return;
    }

    const FileSys::PatchManager pm{title_id, system.GetFileSystemController(),
                                   system.GetContentProvider()};
    const auto loader = Loader::GetLoader(system, file, title_id);
    if (!loader) {
        return;
    }
    show_installed_updates = loader->BootsInstalledUpdate();

    FileSys::VirtualFile update_raw;
    loader->ReadUpdateRaw(update_raw);

    if (!mod_sets_loaded) {
        if (const auto it = Settings::values.mod_sets.find(title_id);
            it != Settings::values.mod_sets.end()) {
            pending_mod_sets = it->second;
        } else {
            pending_mod_sets.clear();
        }
        mod_sets_loaded = true;
    }
    update_items.clear();
    list_items.clear();
    item_model->removeRows(0, item_model->rowCount());

    std::vector<FileSys::Patch> patches = pm.GetPatches(update_raw);

    bool has_enabled_update = false;

    const auto* const nup = loader->GetFileType() == Loader::FileType::NUP
                                ? static_cast<const Loader::AppLoader_NUP*>(loader.get())
                                : nullptr;
    container_update_versions.clear();
    const auto format = QString::fromStdString(Loader::GetFileTypeString(loader->GetFileType()));
    if (nup && nup->ReadContainerUpdateSettingsId() == title_id &&
        !nup->ReadContainerUpdates().empty()) {
        const auto stored = Settings::values.disabled_addons.find(title_id);
        for (const auto& update : nup->ReadContainerUpdates()) {
            container_update_versions.push_back(update.version);
            auto* const name = new QStandardItem(tr("Update (%1)").arg(format));
            name->setData(static_cast<int>(FileSys::PatchType::Update), PATCH_TYPE);
            name->setData(static_cast<quint32>(update.version), NUMERIC_VERSION);
            name->setToolTip(tr("This update is part of the game file."));
            name->setCheckable(true);
            const bool off = stored != Settings::values.disabled_addons.end() &&
                             FileSys::IsUpdateDisabled(stored->second, update.version);
            const auto check_state = off ? Qt::Unchecked : Qt::Checked;
            name->setCheckState(check_state);
            name->setData(static_cast<int>(check_state), LOADED_CHECK_STATE);
            list_items.push_back(QList<QStandardItem*>{
                name, new QStandardItem{QString::fromStdString(update.display_version)}});
            item_model->appendRow(list_items.back());
        }
    } else if (const auto version = loader->ReadContainerUpdateVersion()) {
        auto* const name = new QStandardItem(tr("Update (%1)").arg(format));
        name->setData(static_cast<int>(FileSys::PatchType::Update), PATCH_TYPE);
        name->setToolTip(tr("This update is part of the game file."));
        item_model->appendRow({name, new QStandardItem(QString::fromStdString(*version))});
    }

    for (const auto& patch : patches) {
        if (patch.type == FileSys::PatchType::Update && !show_installed_updates) {
            continue;
        }
        const auto name = QString::fromStdString(patch.name);

        auto* const first_item = new QStandardItem;
        first_item->setText(name);
        first_item->setCheckable(true);
        first_item->setData(static_cast<int>(patch.type), PATCH_TYPE);
        first_item->setData(patch.off_by_default, OFF_BY_DEFAULT);
        if (!patch.description.empty()) {
            first_item->setToolTip(QString::fromStdString(patch.description));
        }

        const bool is_external_update = patch.type == FileSys::PatchType::Update &&
                                        patch.source == FileSys::PatchSource::External &&
                                        patch.numeric_version != 0;

        const bool is_mod = patch.type == FileSys::PatchType::Mod;

        if (is_external_update) {
            first_item->setData(static_cast<quint32>(patch.numeric_version), NUMERIC_VERSION);
        } else if (is_mod) {
            first_item->setData(QString::fromStdString(patch.location), PATCH_LOCATION);
        }

        bool should_enable = patch.enabled;

        if (patch.type == FileSys::PatchType::Update) {
            if (should_enable) {
                if (has_enabled_update) {
                    should_enable = false;
                } else {
                    has_enabled_update = true;
                }
            }
            update_items.push_back(first_item);
        }

        const auto check_state = should_enable ? Qt::Checked : Qt::Unchecked;
        first_item->setCheckState(check_state);
        first_item->setData(static_cast<int>(check_state), LOADED_CHECK_STATE);

        list_items.push_back(QList<QStandardItem*>{
            first_item, new QStandardItem{QString::fromStdString(patch.version)}});
        item_model->appendRow(list_items.back());
    }

    tree_view->resizeColumnToContents(1);
    RefreshModSetControls();
}
