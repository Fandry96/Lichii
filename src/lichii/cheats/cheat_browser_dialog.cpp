// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <vector>

#include <fmt/format.h>

#include <QComboBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "lichii/cheats/cheat_browser_dialog.h"

namespace {

constexpr int kFetchTimeoutMs = 15000;
constexpr int kCheatIndexRole = Qt::UserRole;

} // namespace

CheatBrowserDialog::CheatBrowserDialog(u64 title_id_, QString detected_build_id_, QWidget* parent)
    : QDialog(parent), title_id{title_id_},
      title_id_hex{QString::fromStdString(fmt::format("{:016X}", title_id_))},
      detected_build_id{
          FrontendCommon::CheatDb::NormalizeBuildId(detected_build_id_.toStdString())} {
    network = new QNetworkAccessManager(this);
    timeout_timer = new QTimer(this);
    timeout_timer->setSingleShot(true);
    connect(timeout_timer, &QTimer::timeout, this, [this] {
        if (active_reply) {
            active_reply->abort();
            SetStatus(tr("Request timed out while fetching cheat database."), true);
        }
    });

    BuildUi();
    setWindowTitle(tr("Online Cheat Browser"));
    resize(780, 560);

    // Trigger an initial fetch once the dialog opens.
    QTimer::singleShot(0, this, &CheatBrowserDialog::FetchCatalog);
}

CheatBrowserDialog::~CheatBrowserDialog() {
    CancelActiveFetch();
}

void CheatBrowserDialog::BuildUi() {
    auto* root = new QVBoxLayout(this);
    root->setSpacing(10);

    const QString build_text = detected_build_id
                                   ? QString::fromStdString(*detected_build_id)
                                   : tr("Unknown (all available builds will be listed)");
    title_summary_label =
        new QLabel(tr("<b>Title ID:</b> %1 &nbsp;&nbsp; <b>Detected Build ID:</b> %2")
                       .arg(title_id_hex, build_text),
                   this);
    title_summary_label->setTextFormat(Qt::RichText);
    title_summary_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(title_summary_label);

    auto* source_row = new QHBoxLayout;
    source_row->addWidget(new QLabel(tr("Database URL:"), this));
    source_url_edit = new QLineEdit(
        QString::fromUtf8(FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.data(),
                          static_cast<qsizetype>(
                              FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.size())),
        this);
    source_url_edit->setPlaceholderText(tr("https://.../cheats (expects <TitleID>.json)"));
    source_row->addWidget(source_url_edit, 1);

    fetch_button = new QPushButton(tr("Fetch"), this);
    connect(fetch_button, &QPushButton::clicked, this, &CheatBrowserDialog::FetchCatalog);
    source_row->addWidget(fetch_button);

    reset_url_button = new QPushButton(tr("Reset"), this);
    connect(reset_url_button, &QPushButton::clicked, this, [this] {
        source_url_edit->setText(QString::fromUtf8(
            FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.data(),
            static_cast<qsizetype>(FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.size())));
    });
    source_row->addWidget(reset_url_button);

    import_json_button = new QPushButton(tr("Import JSON…"), this);
    connect(import_json_button, &QPushButton::clicked, this, &CheatBrowserDialog::ImportLocalJson);
    source_row->addWidget(import_json_button);
    root->addLayout(source_row);

    auto* build_row = new QHBoxLayout;
    build_row->addWidget(new QLabel(tr("Build ID:"), this));
    build_selector = new QComboBox(this);
    build_selector->setMinimumWidth(200);
    connect(build_selector, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        ResetBuildSelection();
        PopulateCheatList();
    });
    build_row->addWidget(build_selector);

    match_status_label = new QLabel(this);
    match_status_label->setWordWrap(true);
    build_row->addWidget(match_status_label, 1);
    root->addLayout(build_row);

    auto* filter_row = new QHBoxLayout;
    search_edit = new QLineEdit(this);
    search_edit->setPlaceholderText(tr("Filter cheats by name…"));
    search_edit->setClearButtonEnabled(true);
    connect(search_edit, &QLineEdit::textChanged, this, [this] { PopulateCheatList(); });
    filter_row->addWidget(search_edit, 1);

    select_all_button = new QPushButton(tr("Select All"), this);
    connect(select_all_button, &QPushButton::clicked, this,
            [this] { SetAllVisibleChecked(true); });
    filter_row->addWidget(select_all_button);

    select_none_button = new QPushButton(tr("Select None"), this);
    connect(select_none_button, &QPushButton::clicked, this,
            [this] { SetAllVisibleChecked(false); });
    filter_row->addWidget(select_none_button);
    root->addLayout(filter_row);

    auto* splitter = new QSplitter(Qt::Horizontal, this);
    cheat_list = new QListWidget(splitter);
    cheat_list->setAlternatingRowColors(true);
    cheat_list->setUniformItemSizes(true);
    connect(cheat_list, &QListWidget::itemChanged, this, [this](QListWidgetItem* item) {
        if (item) {
            const auto idx = static_cast<std::size_t>(item->data(kCheatIndexRole).toULongLong());
            if (idx < checked_states.size()) {
                checked_states[idx] = (item->checkState() == Qt::Checked);
            }
        }
        UpdateInstallState();
    });
    connect(cheat_list, &QListWidget::currentItemChanged, this, [this] { UpdateCheatPreview(); });

    code_preview = new QPlainTextEdit(splitter);
    code_preview->setReadOnly(true);
    code_preview->setPlaceholderText(tr("Select a cheat to preview its Atmosphère code…"));
    code_preview->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

    splitter->addWidget(cheat_list);
    splitter->addWidget(code_preview);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 2);
    root->addWidget(splitter, 1);

    auto* pack_row = new QHBoxLayout;
    pack_row->addWidget(new QLabel(tr("Pack folder name:"), this));
    pack_name_edit = new QLineEdit(QStringLiteral("Online Cheats"), this);
    pack_name_edit->setMaxLength(static_cast<int>(FrontendCommon::CheatDb::kMaxPackNameLength));
    pack_row->addWidget(pack_name_edit, 1);
    root->addLayout(pack_row);

    status_label = new QLabel(tr("Ready."), this);
    status_label->setWordWrap(true);
    root->addWidget(status_label);

    auto* footer = new QHBoxLayout;
    footer->addStretch();
    install_button = new QPushButton(tr("Install Selected"), this);
    install_button->setEnabled(false);
    connect(install_button, &QPushButton::clicked, this, &CheatBrowserDialog::InstallSelected);
    footer->addWidget(install_button);

    close_button = new QPushButton(tr("Close"), this);
    connect(close_button, &QPushButton::clicked, this, &QDialog::accept);
    footer->addWidget(close_button);
    root->addLayout(footer);
}

void CheatBrowserDialog::CancelActiveFetch() {
    timeout_timer->stop();
    if (active_reply) {
        active_reply->disconnect(this);
        active_reply->abort();
        active_reply->deleteLater();
        active_reply = nullptr;
    }
}

void CheatBrowserDialog::FetchCatalog() {
    CancelActiveFetch();

    const auto url_str = FrontendCommon::CheatDb::BuildCatalogUrl(
        source_url_edit->text().toStdString(), title_id_hex.toStdString());
    if (!url_str) {
        SetStatus(tr("Invalid database URL or Title ID. Use an https:// base URL."), true);
        return;
    }

    const QUrl url(QString::fromStdString(*url_str));
    if (!url.isValid()) {
        SetStatus(tr("Malformed database URL."), true);
        return;
    }

    response_buffer.clear();
    response_too_large = false;
    fetch_button->setEnabled(false);
    SetStatus(tr("Fetching %1…").arg(url.toString()));

    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Lichii-CheatBrowser/1.0"));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);

    QNetworkReply* reply = network->get(request);
    active_reply = reply;
    timeout_timer->start(kFetchTimeoutMs);

    connect(reply, &QNetworkReply::readyRead, this, [this, reply] {
        if (reply != active_reply) {
            return;
        }
        const QByteArray chunk = reply->readAll();
        if (static_cast<std::size_t>(response_buffer.size() + chunk.size()) >
            FrontendCommon::CheatDb::kMaxCatalogBytes) {
            response_too_large = true;
            reply->abort();
            return;
        }
        response_buffer.append(chunk);
    });

    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        if (reply != active_reply) {
            reply->deleteLater();
            return;
        }
        timeout_timer->stop();
        active_reply = nullptr;
        fetch_button->setEnabled(true);

        const int http_status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const auto net_err = reply->error();
        const QString err_text = reply->errorString();
        reply->deleteLater();

        if (response_too_large) {
            SetStatus(tr("Cheat database file exceeded the 4 MiB safety limit."), true);
            return;
        }
        if (http_status == 404) {
            catalog = {};
            PopulateBuildSelector();
            SetStatus(tr("No online cheats found for Title ID %1 (HTTP 404). You can try another "
                         "database URL or import a local JSON file.")
                          .arg(title_id_hex),
                      false);
            return;
        }
        if (net_err != QNetworkReply::NoError) {
            SetStatus(tr("Failed to fetch cheats: %1").arg(err_text), true);
            return;
        }

        const std::string_view payload(response_buffer.constData(),
                                       static_cast<std::size_t>(response_buffer.size()));
        ApplyParsedCatalog(
            FrontendCommon::CheatDb::ParseTitleCatalogJson(payload, title_id_hex.toStdString()),
            tr("online database"));
    });
}

void CheatBrowserDialog::ImportLocalJson() {
    const QString path = QFileDialog::getOpenFileName(
        this, tr("Import Cheat Database JSON"),
        QStandardPaths::writableLocation(QStandardPaths::DownloadLocation),
        tr("JSON Files (*.json);;All Files (*)"));
    if (path.isEmpty()) {
        return;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        SetStatus(tr("Failed to open %1.").arg(path), true);
        return;
    }
    if (file.size() > static_cast<qint64>(FrontendCommon::CheatDb::kMaxCatalogBytes)) {
        SetStatus(tr("Selected JSON file exceeds the 4 MiB safety limit."), true);
        return;
    }
    const QByteArray bytes = file.readAll();
    const std::string_view payload(bytes.constData(), static_cast<std::size_t>(bytes.size()));
    ApplyParsedCatalog(
        FrontendCommon::CheatDb::ParseTitleCatalogJson(payload, title_id_hex.toStdString()),
        QFileInfo(path).fileName());
}

void CheatBrowserDialog::ApplyParsedCatalog(FrontendCommon::CheatDb::ParseResult parsed,
                                            const QString& source_label) {
    if (!parsed.ok) {
        SetStatus(QString::fromStdString(parsed.error), true);
        return;
    }

    catalog = std::move(parsed.catalog);
    PopulateBuildSelector();

    if (catalog.builds.empty()) {
        SetStatus(tr("Loaded %1, but it contained no valid cheats for this title.")
                      .arg(source_label),
                  false);
        return;
    }

    std::size_t total_cheats = 0;
    for (const auto& build : catalog.builds) {
        total_cheats += build.cheats.size();
    }
    QString summary = tr("Loaded %1 build(s) (%2 valid cheat(s)) from %3.")
                          .arg(catalog.builds.size())
                          .arg(total_cheats)
                          .arg(source_label);
    if (parsed.skipped_invalid_cheats > 0) {
        summary += tr(" Skipped %1 unparseable entry(s).").arg(parsed.skipped_invalid_cheats);
    }
    if (!catalog.attribution.empty()) {
        summary += tr(" Attribution: %1").arg(QString::fromStdString(catalog.attribution));
    }
    SetStatus(summary, false);
}

void CheatBrowserDialog::PopulateBuildSelector() {
    const QSignalBlocker blocker(build_selector);
    build_selector->clear();

    int matched_index = -1;
    for (std::size_t i = 0; i < catalog.builds.size(); ++i) {
        const auto& build = catalog.builds[i];
        const bool is_match = detected_build_id && *detected_build_id == build.build_id;
        QString label = tr("%1 (%2 cheats)")
                            .arg(QString::fromStdString(build.build_id))
                            .arg(build.cheats.size());
        if (is_match) {
            label += tr(" — Exact Match");
            matched_index = static_cast<int>(i);
        }
        build_selector->addItem(label, QString::fromStdString(build.build_id));
    }

    if (matched_index >= 0) {
        build_selector->setCurrentIndex(matched_index);
        match_status_label->setText(
            tr("<span style='color:#2e9d5b;'>Exact match for your game's Build ID.</span>"));
    } else if (catalog.builds.empty()) {
        match_status_label->setText(tr("No builds loaded."));
    } else if (detected_build_id) {
        build_selector->setCurrentIndex(0);
        match_status_label->setText(
            tr("<span style='color:#c77d19;'>No exact match for Build ID %1 — showing other "
               "game versions (cheats may not work on your version).</span>")
                .arg(QString::fromStdString(*detected_build_id)));
    } else {
        build_selector->setCurrentIndex(0);
        match_status_label->setText(
            tr("Build ID could not be detected automatically; choose your game's Build ID."));
    }

    ResetBuildSelection();
    PopulateCheatList();
}

void CheatBrowserDialog::ResetBuildSelection() {
    checked_states.clear();
    const int build_idx = build_selector->currentIndex();
    if (build_idx < 0 || static_cast<std::size_t>(build_idx) >= catalog.builds.size()) {
        return;
    }
    const auto& build = catalog.builds[static_cast<std::size_t>(build_idx)];
    checked_states.resize(build.cheats.size(), false);
    for (std::size_t i = 0; i < build.cheats.size(); ++i) {
        checked_states[i] = build.cheats[i].is_master;
    }
}

void CheatBrowserDialog::PopulateCheatList() {
    const QSignalBlocker blocker(cheat_list);
    cheat_list->clear();
    code_preview->clear();

    const int build_idx = build_selector->currentIndex();
    if (build_idx < 0 || static_cast<std::size_t>(build_idx) >= catalog.builds.size()) {
        UpdateInstallState();
        return;
    }

    const auto& build = catalog.builds[static_cast<std::size_t>(build_idx)];
    if (checked_states.size() != build.cheats.size()) {
        ResetBuildSelection();
    }
    const QString filter = search_edit->text().trimmed();

    for (std::size_t i = 0; i < build.cheats.size(); ++i) {
        const auto& cheat = build.cheats[i];
        const QString display = cheat.is_master
                                    ? tr("[Master] %1").arg(QString::fromStdString(cheat.name))
                                    : QString::fromStdString(cheat.name);
        if (!filter.isEmpty() && !display.contains(filter, Qt::CaseInsensitive)) {
            continue;
        }
        auto* item = new QListWidgetItem(display, cheat_list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(checked_states[i] ? Qt::Checked : Qt::Unchecked);
        item->setData(kCheatIndexRole, static_cast<qulonglong>(i));
    }

    if (cheat_list->count() > 0) {
        cheat_list->setCurrentRow(0);
    }
    UpdateCheatPreview();
    UpdateInstallState();
}

void CheatBrowserDialog::UpdateCheatPreview() {
    const int build_idx = build_selector->currentIndex();
    const QListWidgetItem* current = cheat_list->currentItem();
    if (!current || build_idx < 0 ||
        static_cast<std::size_t>(build_idx) >= catalog.builds.size()) {
        code_preview->clear();
        return;
    }

    const auto cheat_idx = static_cast<std::size_t>(current->data(kCheatIndexRole).toULongLong());
    const auto& build = catalog.builds[static_cast<std::size_t>(build_idx)];
    if (cheat_idx >= build.cheats.size()) {
        code_preview->clear();
        return;
    }

    code_preview->setPlainText(QString::fromStdString(build.cheats[cheat_idx].code));
}

void CheatBrowserDialog::SetAllVisibleChecked(bool checked) {
    const QSignalBlocker blocker(cheat_list);
    const Qt::CheckState state = checked ? Qt::Checked : Qt::Unchecked;
    for (int i = 0; i < cheat_list->count(); ++i) {
        QListWidgetItem* item = cheat_list->item(i);
        item->setCheckState(state);
        const auto idx = static_cast<std::size_t>(item->data(kCheatIndexRole).toULongLong());
        if (idx < checked_states.size()) {
            checked_states[idx] = checked;
        }
    }
    UpdateInstallState();
}

void CheatBrowserDialog::UpdateInstallState() {
    std::size_t selected_count = 0;
    for (const bool checked : checked_states) {
        if (checked) {
            ++selected_count;
        }
    }
    install_button->setEnabled(selected_count > 0);
    install_button->setText(selected_count > 0
                                ? tr("Install Selected (%1)").arg(selected_count)
                                : tr("Install Selected"));
}

void CheatBrowserDialog::InstallSelected() {
    const int build_idx = build_selector->currentIndex();
    if (build_idx < 0 || static_cast<std::size_t>(build_idx) >= catalog.builds.size()) {
        return;
    }

    const auto& build = catalog.builds[static_cast<std::size_t>(build_idx)];
    std::vector<FrontendCommon::CheatDb::CheatItem> selected;
    const std::size_t count = std::min(checked_states.size(), build.cheats.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (checked_states[i]) {
            selected.push_back(build.cheats[i]);
        }
    }

    if (selected.empty()) {
        return;
    }

    const auto load_dir = Common::FS::GetEdenPath(Common::FS::EdenPath::LoadDir);
    const auto install = FrontendCommon::CheatDb::InstallSelectedCheats(
        load_dir, title_id_hex.toStdString(), build.build_id,
        pack_name_edit->text().toStdString(), selected);

    if (!install.ok) {
        QMessageBox::critical(this, tr("Cheat Install Failed"),
                              QString::fromStdString(install.error));
        SetStatus(QString::fromStdString(install.error), true);
        return;
    }

    installed_any = true;
    const QString installed_path =
        QString::fromStdString(Common::FS::PathToUTF8String(install.installed_file));
    SetStatus(tr("Installed %1 cheat(s) into pack \"%2\" (%3).")
                  .arg(install.cheat_count)
                  .arg(QString::fromStdString(install.pack_name), installed_path),
              false);
    QMessageBox::information(
        this, tr("Cheats Installed"),
        tr("Installed %1 cheat(s) into \"%2\".\n\nPath: %3\n\nYou can toggle this cheat pack "
           "on or off from the Add-Ons list.")
            .arg(install.cheat_count)
            .arg(QString::fromStdString(install.pack_name), installed_path));
}

void CheatBrowserDialog::SetStatus(const QString& text, bool is_error) {
    status_label->setText(text);
    status_label->setStyleSheet(is_error ? QStringLiteral("color: #d9534f;") : QString{});
}
