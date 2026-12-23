// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/save_vault_dialog.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <system_error>
#include <thread>

#include <fmt/format.h>

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/save_vault.h"
#include "common/settings.h"
#include "common/uuid.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/savedata_factory.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/loader/loader.h"
#include "frontend_common/data_manager.h"
#include "lichii/game_dialog_layout.h"
#include "lichii/spotlight/confirm.h"
#include "lichii/spotlight/notice.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/config/uisettings.h"

namespace {

namespace Color = Spotlight::Color;
namespace SaveVault = Common::SaveVault;

class VaultPanel final : public QWidget {
public:
    using QWidget::QWidget;

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(Color::StrokeSubtle(), 1));
        painter.setBrush(Color::FillFaint());
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5),
                                Spotlight::Radius::Panel, Spotlight::Radius::Panel);
    }
};

class BadgePill final : public QWidget {
public:
    BadgePill(const QString& text, const QColor& fill_color, const QColor& text_color,
              QWidget* parent = nullptr)
        : QWidget(parent), fill(fill_color) {
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        setFixedHeight(22);
        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(8, 0, 8, 0);
        auto* label = new QLabel(text, this);
        label->setTextFormat(Qt::PlainText);
        label->setFont(Spotlight::Font(11, 600));
        Spotlight::SetTextColor(label, text_color);
        layout->addWidget(label);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(fill);
        painter.drawRoundedRect(rect(), 11, 11);
    }

private:
    QColor fill;
};

QFrame* RowDivider() {
    auto* line = new QFrame;
    line->setFixedHeight(1);
    line->setStyleSheet(QStringLiteral("background: rgba(255, 255, 255, %1); border: none;")
                            .arg(Color::StrokeSubtle().alpha()));
    return line;
}

QLabel* MakeText(const QString& text, int size, int weight, const QColor& color) {
    auto* label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setFont(Spotlight::Font(size, weight));
    Spotlight::SetTextColor(label, color);
    return label;
}

QString FormatTimestamp(u64 timestamp_ms) {
    const QDateTime dt = QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(timestamp_ms));
    return QLocale().toString(dt, QLocale::ShortFormat);
}

QString FormatBytes(u64 bytes) {
    return QString::fromStdString(FrontendCommon::DataManager::ReadableBytesSize(bytes));
}

QString FormatDiffSummary(const std::optional<SaveVault::DiffSummary>& diff) {
    if (!diff.has_value()) {
        return {};
    }
    if (diff->added == 0 && diff->modified == 0 && diff->removed == 0) {
        return SaveVaultDialog::tr("Matches live save");
    }
    QStringList parts;
    if (diff->added > 0) {
        parts << SaveVaultDialog::tr("+%1 added").arg(diff->added);
    }
    if (diff->modified > 0) {
        parts << SaveVaultDialog::tr("%1 modified").arg(diff->modified);
    }
    if (diff->removed > 0) {
        parts << SaveVaultDialog::tr("-%1 removed").arg(diff->removed);
    }
    QString delta_text;
    if (diff->bytes_delta_abs > 0) {
        const QString sign =
            diff->bytes_delta_negative ? QStringLiteral("-") : QStringLiteral("+");
        delta_text = QStringLiteral(" (%1%2)").arg(sign, FormatBytes(diff->bytes_delta_abs));
    } else if (diff->bytes_delta != 0) {
        const bool negative = diff->bytes_delta < 0;
        const u64 abs_delta = negative ? (0ULL - static_cast<u64>(diff->bytes_delta))
                                       : static_cast<u64>(diff->bytes_delta);
        const QString sign = negative ? QStringLiteral("-") : QStringLiteral("+");
        delta_text = QStringLiteral(" (%1%2)").arg(sign, FormatBytes(abs_delta));
    }
    return SaveVaultDialog::tr("Live vs snapshot: %1%2")
        .arg(parts.join(QStringLiteral(", ")), delta_text);
}

struct LiveSaveStats {
    u64 files = 0;
    u64 bytes = 0;
    u64 dirs = 0;
};

bool EndsWithTmpCaseInsensitive(std::string_view fname) {
    if (fname.size() < 4) {
        return false;
    }
    const std::string_view tail = fname.substr(fname.size() - 4);
    return tail[0] == '.' &&
           std::tolower(static_cast<unsigned char>(tail[1])) == 't' &&
           std::tolower(static_cast<unsigned char>(tail[2])) == 'm' &&
           std::tolower(static_cast<unsigned char>(tail[3])) == 'p';
}

LiveSaveStats CountLiveSaveFiles(const std::filesystem::path& live_dir) {
    if (live_dir.empty()) {
        return {};
    }
    const auto write_epoch = SaveVault::GetWriteEpoch(live_dir);
    if (write_epoch != nullptr &&
        write_epoch->writer_thread.load(std::memory_order_acquire) ==
            std::this_thread::get_id()) {
        return {};
    }
    std::shared_lock<std::shared_mutex> live_lk;
    if (write_epoch != nullptr) {
        live_lk = std::shared_lock<std::shared_mutex>{write_epoch->live_mutex};
    }

    std::error_code exists_ec;
    if (!std::filesystem::exists(live_dir, exists_ec) || exists_ec) {
        return {};
    }
    std::error_code dir_check_ec;
    if (!std::filesystem::is_directory(live_dir, dir_check_ec) || dir_check_ec) {
        return {};
    }

    LiveSaveStats stats;
    std::error_code iter_ec;
    for (std::filesystem::recursive_directory_iterator it(live_dir, iter_ec), end;
         it != end && !iter_ec; it.increment(iter_ec)) {
        const auto rel = it->path().lexically_relative(live_dir);
        bool skip = false;
        for (const auto& part : rel) {
            const std::string name = Common::FS::PathToUTF8String(part);
            if (name == ".lichii_save_journal" || name.starts_with(".vault_restore_")) {
                skip = true;
                break;
            }
        }
        if (skip) {
            std::error_code skip_dir_ec;
            if (it->is_directory(skip_dir_ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        const std::string fname = Common::FS::PathToUTF8String(rel.filename());
        if (fname == ".yuzu_save_size" || EndsWithTmpCaseInsensitive(fname)) {
            continue;
        }
        std::error_code status_ec;
        const auto st = it->symlink_status(status_ec);
        if (status_ec || std::filesystem::is_symlink(st)) {
            continue;
        }
        if (std::filesystem::is_directory(st)) {
            ++stats.dirs;
            continue;
        }
        if (!std::filesystem::is_regular_file(st)) {
            continue;
        }
        std::error_code sz_ec;
        const auto sz = it->file_size(sz_ec);
        if (!sz_ec) {
            ++stats.files;
            stats.bytes += static_cast<u64>(sz);
        }
    }
    return stats;
}

} // namespace

SaveVaultDialog::SaveVaultDialog(Core::System& system_, u64 title_id_, const QString& game_title,
                                 const FileSys::VirtualFile& game_file, QWidget* parent)
    : Spotlight::Dialog(parent), system{system_}, title_id{title_id_},
      vault_root{SaveVault::DefaultVaultRoot()} {
    setWindowTitle(tr("Save history"));
    SetIcon(u"clock", Color::Info());
    SetSubtitle(game_title.isEmpty()
                    ? QString::fromStdString(fmt::format("{:016X}", title_id))
                    : game_title);
    setModal(true);
    const Spotlight::GameDialogLayout metrics(this);
    metrics.Apply(this, 680);

    ResolveScopes(game_file);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(metrics.active ? metrics.Gap() : 14);

    auto* top_row = new QHBoxLayout;
    top_row->setSpacing(metrics.active ? metrics.Gap() : 10);

    if (scopes.size() > 1) {
        scope_combo = new QComboBox(this);
        for (const auto& scope : scopes) {
            scope_combo->addItem(scope.display_name);
        }
        scope_combo->setCurrentIndex(current_scope_index);
        metrics.StyleField(scope_combo);
        connect(scope_combo, &QComboBox::currentIndexChanged, this, [this](int idx) {
            current_scope_index = idx;
            RefreshSnapshots();
        });
        top_row->addWidget(scope_combo);
    } else if (!scopes.empty()) {
        scope_label = MakeText(scopes.front().display_name, metrics.active ? metrics.Text() : 13,
                               600, Color::TextSecondary());
        top_row->addWidget(scope_label);
    }

    live_summary = MakeText({}, metrics.active ? metrics.Text() : 12, 500, Color::TextMuted());
    top_row->addWidget(live_summary, 1);

    snapshot_button = new Spotlight::PillButton(
        tr("Snapshot now"), QStringLiteral("camera"), Spotlight::PillButton::Kind::Accent, 36, this);
    snapshot_button->setEnabled(title_id != 0 && !scopes.empty() && !system.IsPoweredOn());
    if (system.IsPoweredOn()) {
        snapshot_button->setToolTip(
            tr("Manual snapshots from settings are unavailable while emulation is running."));
    }
    metrics.StyleButton(snapshot_button, false);
    connect(snapshot_button, &QAbstractButton::clicked, this,
            &SaveVaultDialog::CreateManualSnapshot);
    top_row->addWidget(snapshot_button);
    layout->addLayout(top_row);

    auto_snapshot_check = new QCheckBox(tr("Automatic snapshots on save"), this);
    auto_snapshot_check->setChecked(Settings::values.enable_save_vault.GetValue());
    auto_snapshot_check->setFocusPolicy(Qt::StrongFocus);
    auto_snapshot_check->setToolTip(
        tr("Automatically record compressed save snapshots in the background when games commit "
           "saves (throttled to 30 seconds)."));
    if (metrics.active) {
        metrics.WrapCheck(auto_snapshot_check);
    }
    connect(auto_snapshot_check, &QCheckBox::toggled, this, [](bool checked) {
        Settings::values.enable_save_vault.SetValue(checked);
        UISettings::values.configuration_applied = true;
    });
    layout->addWidget(auto_snapshot_check);

    auto* info_label = MakeText(
        tr("Auto-snapshots record newly committed saves in the background (when enabled, throttled "
           "to 30 s). Manual snapshots capture the current live save anytime emulation is stopped."),
        metrics.active ? metrics.Text() : 12, 400, Color::TextMuted());
    info_label->setWordWrap(true);
    layout->addWidget(info_label);

    notice = new Spotlight::Notice(this);
    if (metrics.active) {
        notice->setFont(Spotlight::Font(metrics.Text(), 400));
    }
    notice->hide();
    layout->addWidget(notice);

    if (system.IsPoweredOn()) {
        ShowNotice(tr("Emulation is currently running. Stop the game to restore snapshots."), false,
                   true);
    }

    auto* panel = new VaultPanel(this);
    auto* panel_layout = new QVBoxLayout(panel);
    panel_layout->setContentsMargins(16, 8, 16, 8);
    panel_layout->setSpacing(0);

    rows_container = new QWidget(panel);
    rows_container->setProperty("spotlightTransparent", true);
    rows_layout = new QVBoxLayout(rows_container);
    rows_layout->setContentsMargins(0, 0, 0, 0);
    rows_layout->setSpacing(0);

    auto* scroll = new QScrollArea(panel);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFocusPolicy(Qt::NoFocus);
    scroll->setFixedHeight(
        metrics.active ? qBound(180, metrics.body_height - metrics.Px(150, 105), 520) : 340);
    scroll->setWidget(rows_container);
    panel_layout->addWidget(scroll);
    layout->addWidget(panel);

    auto* footer = new QHBoxLayout;
    footer->addStretch();
    auto* close_btn = new Spotlight::PillButton(
        tr("Close"), {}, Spotlight::PillButton::Kind::Control, 38, this);
    metrics.StyleButton(close_btn, true);
    connect(close_btn, &QAbstractButton::clicked, this, &QDialog::accept);
    footer->addWidget(close_btn);
    layout->addLayout(footer);

    RefreshSnapshots();
    if (metrics.active) {
        QWidget* initial_focus = snapshot_button->isEnabled()
                                     ? static_cast<QWidget*>(snapshot_button)
                                     : static_cast<QWidget*>(close_btn);
        initial_focus->setFocus(Qt::TabFocusReason);
    }
}

SaveVaultDialog::~SaveVaultDialog() = default;

void SaveVaultDialog::ResolveScopes(const FileSys::VirtualFile& game_file) {
    scopes.clear();
    current_scope_index = 0;

    const auto [user_save_size, device_save_size] = [this, &game_file] {
        const FileSys::PatchManager pm{title_id, system.GetFileSystemController(),
                                       system.GetContentProvider()};
        const auto control = pm.GetControlMetadata().first;
        if (control != nullptr) {
            return std::make_pair(control->GetDefaultNormalSaveSize(),
                                  control->GetDeviceSaveDataSize());
        }
        if (game_file != nullptr) {
            const auto loader = Loader::GetLoader(system, game_file);
            if (loader != nullptr) {
                FileSys::NACP nacp{};
                loader->ReadControlData(nacp);
                return std::make_pair(nacp.GetDefaultNormalSaveSize(),
                                      nacp.GetDeviceSaveDataSize());
            }
        }
        return std::make_pair(u64{0}, u64{0});
    }();

    const auto save_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
    auto vfs_save_dir = system.GetFilesystem()->OpenDirectory(Common::FS::PathToUTF8String(save_dir),
                                                            FileSys::OpenMode::Read);

    auto make_live_path = [&](FileSys::SaveDataType type, u128 user_id) {
        if (vfs_save_dir == nullptr) {
            return save_dir /
                   Common::FS::ToU8String(fmt::format("user/save/{:016X}/{:016X}{:016X}/{:016X}", 0,
                                                      user_id[1], user_id[0], title_id));
        }
        const auto rel = FileSys::SaveDataFactory::GetFullPath(
            {}, vfs_save_dir, FileSys::SaveDataSpaceId::User, type, title_id, user_id, 0);
        return Common::FS::ConcatPathSafe(save_dir, rel);
    };

    const auto device_live_dir = make_live_path(FileSys::SaveDataType::Device, u128{});
    const u64 device_vault_title_id =
        SaveVault::ResolveVaultTitleIdFromSaveDir(device_live_dir, title_id);
    const bool has_device_save{
        device_save_size > 0 ||
        !Common::SaveVault::ListSnapshots(vault_root, device_vault_title_id, "device").empty()};
    const bool has_account_save{user_save_size > 0 || device_save_size == 0};

    if (has_device_save) {
        scopes.push_back(ScopeInfo{
            .vault_title_id = device_vault_title_id,
            .scope_id = "device",
            .display_name = tr("Device save"),
            .live_save_dir = device_live_dir,
        });
    }

    if (!has_account_save) {
        return;
    }

    auto& profile_manager = system.GetProfileManager();
    const auto current_idx =
        static_cast<std::size_t>(std::max(0, Settings::values.current_user.GetValue()));
    const auto active_uuid = profile_manager.GetUser(current_idx);
    const auto uuids = profile_manager.FindExistingProfileUUIDs();

    for (const auto& uuid : uuids) {
        Service::Account::ProfileBase base{};
        QString name = QString::fromStdString(uuid.RawString());
        if (profile_manager.GetProfileBase(uuid, base)) {
            const std::string utf8_name = Common::FS::BufferToUTF8String(base.username);
            if (!utf8_name.empty()) {
                name = QString::fromStdString(utf8_name);
            }
        }
        const u128 uid = uuid.AsU128();
        const std::string scope_id = fmt::format("{:016X}{:016X}", uid[1], uid[0]);
        if (active_uuid.has_value() && *active_uuid == uuid) {
            current_scope_index = static_cast<int>(scopes.size());
        }
        const auto account_live_dir = make_live_path(FileSys::SaveDataType::Account, uid);
        scopes.push_back(ScopeInfo{
            .vault_title_id =
                SaveVault::ResolveVaultTitleIdFromSaveDir(account_live_dir, title_id),
            .scope_id = scope_id,
            .display_name = name,
            .live_save_dir = account_live_dir,
        });
    }

    if (scopes.empty()) {
        const auto fallback_uuid = Common::UUID::MakeDefault();
        const u128 uid = fallback_uuid.AsU128();
        const auto fallback_live_dir = make_live_path(FileSys::SaveDataType::Account, uid);
        scopes.push_back(ScopeInfo{
            .vault_title_id =
                SaveVault::ResolveVaultTitleIdFromSaveDir(fallback_live_dir, title_id),
            .scope_id = fmt::format("{:016X}{:016X}", uid[1], uid[0]),
            .display_name = tr("Default profile"),
            .live_save_dir = fallback_live_dir,
        });
    }
}

const SaveVaultDialog::ScopeInfo* SaveVaultDialog::CurrentScope() const {
    if (current_scope_index < 0 ||
        static_cast<std::size_t>(current_scope_index) >= scopes.size()) {
        return nullptr;
    }
    return &scopes[static_cast<std::size_t>(current_scope_index)];
}

void SaveVaultDialog::ShowNotice(const QString& text, bool is_error, bool is_warning) {
    if (text.isEmpty()) {
        notice->hide();
        return;
    }
    if (is_error) {
        notice->SetTone(Spotlight::Notice::Tone::Error);
    } else if (is_warning) {
        notice->SetTone(Spotlight::Notice::Tone::Warning);
    } else {
        notice->SetTone(Spotlight::Notice::Tone::Success);
    }
    notice->setText(text);
    notice->show();
}

void SaveVaultDialog::RefreshSnapshots(bool reuse_cached_live) {
    while (QLayoutItem* item = rows_layout->takeAt(0)) {
        if (QWidget* w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }

    const ScopeInfo* scope = CurrentScope();
    if (scope == nullptr) {
        cached_live_summary.reset();
        cached_live_scope_index = -1;
        live_summary->setText({});
        rows_layout->addStretch();
        return;
    }

    const bool powered_on = system.IsPoweredOn();
    const bool can_reuse = reuse_cached_live && !powered_on &&
                           cached_live_scope_index == current_scope_index &&
                           cached_live_summary.has_value();
    if (!can_reuse) {
        cached_live_summary = SaveVault::CaptureLiveSaveSummary(scope->live_save_dir);
        cached_live_scope_index = current_scope_index;
    }

    if (cached_live_summary.has_value()) {
        if (cached_live_summary->file_count == 0 && cached_live_summary->empty_dir_count == 0) {
            live_summary->setText(tr("Live save: empty"));
        } else {
            live_summary->setText(
                tr("Live save: %n file(s)", nullptr,
                   static_cast<int>(cached_live_summary->file_count)) +
                QStringLiteral(" · ") + FormatBytes(cached_live_summary->total_bytes));
        }
    } else {
        const auto live_stats = CountLiveSaveFiles(scope->live_save_dir);
        if (live_stats.files == 0 && live_stats.dirs == 0) {
            live_summary->setText(tr("Live save: empty"));
        } else {
            live_summary->setText(
                tr("Live save: %n file(s)", nullptr, static_cast<int>(live_stats.files)) +
                QStringLiteral(" · ") + FormatBytes(live_stats.bytes));
        }
    }

    const Spotlight::GameDialogLayout metrics(this);
    const auto snapshots =
        SaveVault::ListSnapshots(vault_root, scope->vault_title_id, scope->scope_id);
    if (snapshots.empty()) {
        auto* empty_wrap = new QWidget(rows_container);
        empty_wrap->setProperty("spotlightTransparent", true);
        auto* empty_layout = new QVBoxLayout(empty_wrap);
        empty_layout->setContentsMargins(16, 48, 16, 48);
        auto* empty_label = MakeText(
            tr("No snapshots yet. Click Snapshot now to create a manual backup."),
            metrics.active ? metrics.Text() : 13, 500, Color::TextMuted());
        empty_label->setWordWrap(true);
        empty_label->setAlignment(Qt::AlignCenter);
        empty_layout->addWidget(empty_label);
        rows_layout->addWidget(empty_wrap);
        rows_layout->addStretch();
        return;
    }

    const int circle_diameter = metrics.active ? metrics.Px(46, metrics.phone ? 38 : 34) : 32;
    for (std::size_t i = 0; i < snapshots.size(); ++i) {
        if (i > 0) {
            rows_layout->addWidget(RowDivider());
        }
        const auto& snap = snapshots[i];
        auto* row = new QWidget(rows_container);
        row->setProperty("spotlightTransparent", true);
        auto* row_layout = new QHBoxLayout(row);
        row_layout->setContentsMargins(4, 12, 4, 12);
        row_layout->setSpacing(10);

        auto* info_col = new QVBoxLayout;
        info_col->setSpacing(4);

        auto* title_line = new QHBoxLayout;
        title_line->setSpacing(8);

        const QString ts_text = FormatTimestamp(snap.timestamp_ms);
        const QString display_name =
            snap.label.empty() ? ts_text : QString::fromStdString(snap.label);
        auto* title_lbl =
            MakeText(display_name, metrics.active ? metrics.ButtonText() : 14, 600, Color::Text());
        title_line->addWidget(title_lbl);

        if (!snap.label.empty()) {
            title_line->addWidget(
                MakeText(ts_text, metrics.active ? metrics.Text() : 12, 400, Color::TextMuted()));
        }

        switch (snap.trigger) {
        case SaveVault::Trigger::AutoCommit:
            title_line->addWidget(
                new BadgePill(tr("Auto"), Color::Control(), Color::TextSecondary(), row));
            break;
        case SaveVault::Trigger::PreRestore:
            title_line->addWidget(new BadgePill(
                tr("Pre-Restore"), Color::WithAlpha(Color::Warning(), 0x2c), Color::Warning(), row));
            break;
        case SaveVault::Trigger::Manual:
            title_line->addWidget(new BadgePill(
                tr("Manual"), Color::WithAlpha(Color::Info(), 0x2c), Color::Info(), row));
            break;
        }

        if (snap.pinned) {
            title_line->addWidget(new BadgePill(
                tr("Pinned"), Color::AccentSoft(), Color::Accent(), row));
        }
        title_line->addStretch();
        info_col->addLayout(title_line);

        const QString size_line =
            tr("%n file(s)", nullptr, static_cast<int>(snap.file_count)) + QStringLiteral(" · ") +
            FormatBytes(snap.total_bytes);
        std::optional<SaveVault::DiffSummary> diff;
        if (cached_live_summary.has_value()) {
            diff = SaveVault::DiffSnapshotAgainstLiveSummary(snap, *cached_live_summary);
        }
        const QString diff_text = FormatDiffSummary(diff);
        const QString detail_text =
            diff_text.isEmpty() ? size_line : (size_line + QStringLiteral(" · ") + diff_text);
        auto* detail_lbl = MakeText(detail_text, metrics.active ? metrics.Text() : 12, 400,
                                    Color::TextSecondary());
        detail_lbl->setWordWrap(true);
        info_col->addWidget(detail_lbl);

        row_layout->addLayout(info_col, 1);

        auto* pin_btn = new Spotlight::CircleButton(QStringLiteral("push-pin"), circle_diameter, row);
        const QString pin_tip = snap.pinned ? tr("Unpin snapshot") : tr("Pin snapshot");
        pin_btn->setToolTip(pin_tip);
        pin_btn->setAccessibleName(pin_tip);
        pin_btn->setFocusPolicy(Qt::StrongFocus);
        if (snap.pinned) {
            pin_btn->SetTint(Color::Accent());
        }
        connect(pin_btn, &QAbstractButton::clicked, this,
                [this, id = snap.id, pinned = snap.pinned, label = snap.label] {
                    TogglePinSnapshot(id, pinned, label);
                });
        row_layout->addWidget(pin_btn);

        auto* label_btn =
            new Spotlight::CircleButton(QStringLiteral("pencil-simple"), circle_diameter, row);
        const QString label_tip = tr("Pin or rename label");
        label_btn->setToolTip(label_tip);
        label_btn->setAccessibleName(label_tip);
        label_btn->setFocusPolicy(Qt::StrongFocus);
        connect(label_btn, &QAbstractButton::clicked, this,
                [this, id = snap.id, pinned = snap.pinned, label = snap.label] {
                    EditSnapshotLabel(id, pinned, label);
                });
        row_layout->addWidget(label_btn);

        auto* restore_btn = new Spotlight::PillButton(
            tr("Restore"), QStringLiteral("arrow-counter-clockwise"),
            Spotlight::PillButton::Kind::Control, 32, row);
        restore_btn->setEnabled(!powered_on);
        if (powered_on) {
            restore_btn->setToolTip(tr("Restore is unavailable while emulation is running."));
        }
        metrics.StyleButton(restore_btn, false);
        connect(restore_btn, &QAbstractButton::clicked, this,
                [this, id = snap.id, display_name] { RestoreSnapshotById(id, display_name); });
        row_layout->addWidget(restore_btn);

        auto* delete_btn =
            new Spotlight::CircleButton(QStringLiteral("trash"), circle_diameter, row);
        delete_btn->SetTint(Color::Destructive());
        const QString delete_tip = tr("Delete snapshot");
        delete_btn->setToolTip(delete_tip);
        delete_btn->setAccessibleName(delete_tip);
        delete_btn->setFocusPolicy(Qt::StrongFocus);
        connect(delete_btn, &QAbstractButton::clicked, this,
                [this, id = snap.id, display_name] { DeleteSnapshotById(id, display_name); });
        row_layout->addWidget(delete_btn);

        rows_layout->addWidget(row);
    }
    rows_layout->addStretch();
}

void SaveVaultDialog::CreateManualSnapshot() {
    const ScopeInfo* scope = CurrentScope();
    if (scope == nullptr) {
        return;
    }
    const auto live_stats = CountLiveSaveFiles(scope->live_save_dir);
    if (live_stats.files == 0 && live_stats.dirs == 0) {
        ShowNotice(tr("Cannot create snapshot: live save folder is empty or does not exist yet."),
                   false, true);
        return;
    }
    const auto created = SaveVault::CreateSnapshot(vault_root, scope->vault_title_id,
                                                   scope->scope_id, scope->live_save_dir,
                                                   SaveVault::Trigger::Manual);
    if (!created.has_value()) {
        ShowNotice(tr("Failed to create manual snapshot."), true);
        return;
    }
    ShowNotice(tr("Manual snapshot saved."), false);
    RefreshSnapshots(false);
}

void SaveVaultDialog::TogglePinSnapshot(const std::string& snapshot_id, bool currently_pinned,
                                        const std::string& current_label) {
    const ScopeInfo* scope = CurrentScope();
    if (scope == nullptr) {
        return;
    }
    if (!SaveVault::SetSnapshotPinnedAndLabel(vault_root, scope->vault_title_id, scope->scope_id,
                                              snapshot_id, !currently_pinned, current_label)) {
        ShowNotice(tr("Failed to update snapshot pin state."), true);
        return;
    }
    RefreshSnapshots(true);
}

void SaveVaultDialog::EditSnapshotLabel(const std::string& snapshot_id, bool currently_pinned,
                                        const std::string& current_label) {
    const ScopeInfo* scope = CurrentScope();
    if (scope == nullptr) {
        return;
    }
    Spotlight::Dialog editor(this);
    editor.setWindowTitle(tr("Snapshot label"));
    editor.SetIcon(u"pencil-simple", Color::Info());
    const Spotlight::GameDialogLayout editor_metrics(&editor);
    editor_metrics.Apply(&editor, 420);

    auto* layout = new QVBoxLayout(&editor);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(editor_metrics.active ? editor_metrics.Gap() : 12);

    auto* input = new QLineEdit(QString::fromStdString(current_label), &editor);
    input->setPlaceholderText(tr("Optional label (e.g. Before final boss)"));
    input->setMaxLength(120);
    if (editor_metrics.active) {
        input->setFont(Spotlight::Font(editor_metrics.Text(), 500));
        editor_metrics.StyleField(input);
    }
    layout->addWidget(input);

    auto* pin_check = new QCheckBox(
        tr("Pin snapshot (exempt from automatic pruning)"), &editor);
    pin_check->setChecked(currently_pinned);
    pin_check->setFocusPolicy(Qt::StrongFocus);
    if (editor_metrics.active) {
        editor_metrics.WrapCheck(pin_check);
    }
    layout->addWidget(pin_check);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, &editor);
    if (editor_metrics.active) {
        for (auto* button : buttons->buttons()) {
            editor_metrics.StyleButton(button, true);
        }
    }
    connect(buttons, &QDialogButtonBox::accepted, &editor, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &editor, &QDialog::reject);
    layout->addWidget(buttons);

    if (editor.exec() != QDialog::Accepted) {
        return;
    }
    const std::string new_label = input->text().trimmed().toStdString();
    if (!SaveVault::SetSnapshotPinnedAndLabel(vault_root, scope->vault_title_id, scope->scope_id,
                                              snapshot_id, pin_check->isChecked(), new_label)) {
        ShowNotice(tr("Failed to save snapshot label."), true);
        return;
    }
    ShowNotice(tr("Snapshot updated."), false);
    RefreshSnapshots(true);
}

void SaveVaultDialog::RestoreSnapshotById(const std::string& snapshot_id,
                                          const QString& display_name) {
    if (system.IsPoweredOn()) {
        ShowNotice(tr("Stop emulation before restoring a save snapshot."), true);
        return;
    }
    const ScopeInfo* scope = CurrentScope();
    if (scope == nullptr) {
        return;
    }
    Spotlight::ConfirmDialog confirm(
        this, tr("Restore save snapshot?"),
        tr("Your current save data will be backed up automatically as a Pre-Restore snapshot "
           "before restoring \"%1\".")
            .arg(display_name),
        tr("Restore"), QStringLiteral("arrow-counter-clockwise"));
    if (confirm.exec() != QDialog::Accepted) {
        return;
    }

    const auto result = SaveVault::RestoreSnapshot(vault_root, scope->vault_title_id,
                                                   scope->scope_id, snapshot_id,
                                                   scope->live_save_dir);
    if (!result.success) {
        ShowNotice(tr("Restore failed: %1").arg(QString::fromStdString(result.error)), true);
        return;
    }
    QString message = result.pre_restore_snapshot.has_value()
                          ? tr("Snapshot restored. Your previous save was backed up automatically "
                               "first.")
                          : tr("Snapshot restored.");
    if (result.recovery_dir.has_value()) {
        message += QStringLiteral(" ") +
                   tr("Excluded live files were preserved in: %1")
                       .arg(QString::fromStdString(
                           Common::FS::PathToUTF8String(*result.recovery_dir)));
    }
    if (result.retained_previous_dir.has_value()) {
        message += QStringLiteral(" ") +
                   tr("Previous save folder was retained at: %1")
                       .arg(QString::fromStdString(
                           Common::FS::PathToUTF8String(*result.retained_previous_dir)));
    }
    const bool has_warning = !result.warning.empty() || result.retained_previous_dir.has_value();
    if (!result.warning.empty()) {
        message += QStringLiteral(" ") + QString::fromStdString(result.warning);
    }
    ShowNotice(message, false, has_warning);
    RefreshSnapshots();
}

void SaveVaultDialog::DeleteSnapshotById(const std::string& snapshot_id,
                                         const QString& display_name) {
    const ScopeInfo* scope = CurrentScope();
    if (scope == nullptr) {
        return;
    }
    Spotlight::ConfirmDialog confirm(
        this, tr("Delete snapshot?"),
        tr("Delete \"%1\" from save history? Any unused compressed blobs will be removed.")
            .arg(display_name),
        tr("Delete"), QStringLiteral("trash"));
    if (confirm.exec() != QDialog::Accepted) {
        return;
    }

    if (!SaveVault::DeleteSnapshot(vault_root, scope->vault_title_id, scope->scope_id,
                                   snapshot_id)) {
        ShowNotice(tr("Failed to delete snapshot."), true);
        return;
    }
    ShowNotice(tr("Snapshot deleted."), false);
    RefreshSnapshots(true);
}
