// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <span>
#include <vector>

#include <fmt/format.h>

#include <QBoxLayout>
#include <QComboBox>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScreen>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/settings.h"
#include "lichii/cheats/cheat_browser_dialog.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/settings_metrics.h"
#include "lichii/spotlight/theme.h"
#include "qt_common/abstract/frontend.h"

namespace {

constexpr int kFetchTimeoutMs = 15000;
constexpr int kCheatIndexRole = Qt::UserRole;

QRect HostWindowArea(const QWidget* dialog) {
    const QWidget* host = dialog;
    while (host != nullptr && host->parentWidget() != nullptr) {
        host = host->parentWidget()->window();
    }
    if (host != nullptr && host != dialog && host->isVisible()) {
        return host->geometry();
    }
    if (const QScreen* scr = dialog != nullptr ? dialog->screen() : nullptr) {
        return scr->availableGeometry();
    }
    return QRect(0, 0, 1280, 720);
}

} // namespace

CheatBrowserDialog::CheatBrowserDialog(u64 title_id_, QString detected_build_id_,
                                       std::vector<std::string> disabled_addons_,
                                       u64 parent_title_id_, QWidget* parent)
    : QDialog(parent),
      title_id_hex{QString::fromStdString(fmt::format("{:016X}", title_id_))},
      parent_title_id{parent_title_id_},
      detected_build_id{
          FrontendCommon::CheatDb::NormalizeBuildId(detected_build_id_.toStdString())},
      pending_disabled_addons{std::move(disabled_addons_)} {
    network = new QNetworkAccessManager(this);
    timeout_timer = new QTimer(this);
    timeout_timer->setSingleShot(true);
    connect(timeout_timer, &QTimer::timeout, this, [this] {
        if (active_reply) {
            timed_out = true;
            active_reply->abort();
        }
    });

    BuildUi();
    setWindowTitle(tr("Online Cheat Browser"));
    if (Spotlight::IsBigPictureActive()) {
        const QRect area = HostWindowArea(this);
        const Spotlight::SettingsMetrics metrics(area.size());
        if (metrics.Phone()) {
            resize(area.size());
        } else {
            const int margin = metrics.Px(96, 40, 0);
            const int target_w = std::min(metrics.Px(1160, 860, area.width()),
                                          std::max(480, area.width() - margin));
            const int target_h = std::min(metrics.Px(800, 620, area.height()),
                                          std::max(360, area.height() - margin));
            resize(target_w, target_h);
        }
        cheat_list->setFocus();
    } else {
        resize(780, 560);
    }

    // Trigger an initial fetch once the dialog opens.
    QTimer::singleShot(0, this, &CheatBrowserDialog::FetchCatalog);
}

CheatBrowserDialog::~CheatBrowserDialog() {
    CancelActiveFetch();
}

bool CheatBrowserDialog::eventFilter(QObject* watched, QEvent* event) {
    if (watched == cheat_list && event->type() == QEvent::KeyPress) {
        const auto* key_event = static_cast<const QKeyEvent*>(event);
        if ((key_event->key() == Qt::Key_Return || key_event->key() == Qt::Key_Enter) &&
            key_event->modifiers() == Qt::NoModifier) {
            if (QListWidgetItem* item = cheat_list->currentItem();
                item != nullptr && (item->flags() & Qt::ItemIsUserCheckable)) {
                item->setCheckState(item->checkState() == Qt::Checked ? Qt::Unchecked
                                                                      : Qt::Checked);
                return true;
            }
        }
    }
    return QDialog::eventFilter(watched, event);
}

void CheatBrowserDialog::BuildUi() {
    const bool bp = Spotlight::IsBigPictureActive();
    const Spotlight::SettingsMetrics metrics(HostWindowArea(this).size());
    const bool phone = bp && metrics.Phone();

    auto* root = new QVBoxLayout(this);
    root->setSpacing(bp ? metrics.Px(16, 11, 10) : 10);
    if (bp) {
        const int margin = metrics.Px(24, 16, 12);
        root->setContentsMargins(margin, margin, margin, margin);
    }

    const QString build_text = detected_build_id
                                   ? QString::fromStdString(*detected_build_id)
                                   : tr("Unknown (all available builds will be listed)");
    title_summary_label =
        new QLabel(tr("<b>Title ID:</b> %1 &nbsp;&nbsp; <b>Detected Build ID:</b> %2")
                       .arg(title_id_hex, build_text),
                   this);
    title_summary_label->setTextFormat(Qt::RichText);
    title_summary_label->setWordWrap(true);
    title_summary_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    root->addWidget(title_summary_label);

    auto* source_row = new QBoxLayout(phone ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    source_row->setSpacing(bp ? metrics.Px(12, 8, 8) : 6);
    auto* source_label = new QLabel(tr("Database URL:"), this);
    source_row->addWidget(source_label);
    source_url_edit = new QLineEdit(
        QString::fromUtf8(FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.data(),
                          static_cast<qsizetype>(
                              FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.size())),
        this);
    source_url_edit->setPlaceholderText(tr("https://.../cheats (expects <TitleID>.json)"));
    source_row->addWidget(source_url_edit, phone ? 0 : 1);

    auto* source_buttons = new QHBoxLayout;
    source_buttons->setSpacing(bp ? metrics.Px(10, 8, 6) : 6);
    fetch_button = new QPushButton(tr("Fetch"), this);
    connect(fetch_button, &QPushButton::clicked, this, &CheatBrowserDialog::FetchCatalog);
    connect(source_url_edit, &QLineEdit::returnPressed, this, [this] {
        if (fetch_button->isEnabled()) {
            FetchCatalog();
        }
    });
    source_buttons->addWidget(fetch_button);

    reset_url_button = new QPushButton(tr("Reset"), this);
    connect(reset_url_button, &QPushButton::clicked, this, [this] {
        source_url_edit->setText(QString::fromUtf8(
            FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.data(),
            static_cast<qsizetype>(FrontendCommon::CheatDb::kDefaultDatabaseBaseUrl.size())));
    });
    source_buttons->addWidget(reset_url_button);

    import_json_button = new QPushButton(tr("Import JSON…"), this);
    connect(import_json_button, &QPushButton::clicked, this, &CheatBrowserDialog::ImportLocalJson);
    source_buttons->addWidget(import_json_button);
    source_row->addLayout(source_buttons);
    root->addLayout(source_row);

    auto* build_row = new QBoxLayout(phone ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    build_row->setSpacing(bp ? metrics.Px(12, 8, 6) : 6);
    auto* build_label = new QLabel(tr("Build ID:"), this);
    build_row->addWidget(build_label);
    build_selector = new QComboBox(this);
    build_selector->setMinimumWidth(phone ? 0 : (bp ? metrics.Px(280, 200, 0) : 200));
    connect(build_selector, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] {
        UpdateBuildMatchLabel();
        ResetBuildSelection();
        PopulateCheatList();
    });
    build_row->addWidget(build_selector);

    match_status_label = new QLabel(this);
    match_status_label->setWordWrap(true);
    build_row->addWidget(match_status_label, phone ? 0 : 1);
    root->addLayout(build_row);

    auto* filter_row = new QBoxLayout(phone ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    filter_row->setSpacing(bp ? metrics.Px(12, 8, 8) : 6);
    search_edit = new QLineEdit(this);
    search_edit->setPlaceholderText(tr("Filter cheats by name…"));
    search_edit->setClearButtonEnabled(true);
    connect(search_edit, &QLineEdit::textChanged, this, [this] { PopulateCheatList(); });
    filter_row->addWidget(search_edit, phone ? 0 : 1);

    auto* filter_buttons = new QHBoxLayout;
    filter_buttons->setSpacing(bp ? metrics.Px(10, 8, 6) : 6);
    select_all_button = new QPushButton(tr("Select All"), this);
    connect(select_all_button, &QPushButton::clicked, this,
            [this] { SetAllVisibleChecked(true); });
    filter_buttons->addWidget(select_all_button);

    select_none_button = new QPushButton(tr("Select None"), this);
    connect(select_none_button, &QPushButton::clicked, this,
            [this] { SetAllVisibleChecked(false); });
    filter_buttons->addWidget(select_none_button);
    filter_row->addLayout(filter_buttons);
    root->addLayout(filter_row);

    auto* splitter = new QSplitter(phone ? Qt::Vertical : Qt::Horizontal, this);
    cheat_list = new QListWidget(splitter);
    cheat_list->setAlternatingRowColors(true);
    cheat_list->setUniformItemSizes(true);
    cheat_list->installEventFilter(this);
    connect(cheat_list, &QListWidget::itemChanged, this, [this](QListWidgetItem* item) {
        if (item) {
            const auto idx = static_cast<std::size_t>(item->data(kCheatIndexRole).toULongLong());
            if (idx < checked_states.size()) {
                const bool is_checked = (item->checkState() == Qt::Checked);
                checked_states[idx] = is_checked;
                // Keep master codes mutually exclusive since TextCheatParser rejects multiple
                // master blocks with opcodes in a single cheat file.
                const int build_idx = build_selector->currentIndex();
                if (is_checked && build_idx >= 0 &&
                    static_cast<std::size_t>(build_idx) < catalog.builds.size()) {
                    const auto& build = catalog.builds[static_cast<std::size_t>(build_idx)];
                    if (idx < build.cheats.size() && build.cheats[idx].is_master) {
                        const QSignalBlocker blocker(cheat_list);
                        for (std::size_t j = 0; j < build.cheats.size() && j < checked_states.size();
                             ++j) {
                            if (j != idx && build.cheats[j].is_master && checked_states[j]) {
                                checked_states[j] = false;
                            }
                        }
                        for (int row = 0; row < cheat_list->count(); ++row) {
                            QListWidgetItem* other = cheat_list->item(row);
                            const auto other_idx = static_cast<std::size_t>(
                                other->data(kCheatIndexRole).toULongLong());
                            if (other_idx != idx && other_idx < checked_states.size() &&
                                !checked_states[other_idx] &&
                                other->checkState() == Qt::Checked) {
                                other->setCheckState(Qt::Unchecked);
                            }
                        }
                    }
                }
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

    auto* pack_row = new QBoxLayout(phone ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    pack_row->setSpacing(bp ? metrics.Px(12, 8, 6) : 6);
    auto* pack_label = new QLabel(tr("Pack folder name:"), this);
    pack_row->addWidget(pack_label);
    pack_name_edit = new QLineEdit(QStringLiteral("Online Cheats"), this);
    pack_name_edit->setMaxLength(static_cast<int>(FrontendCommon::CheatDb::kMaxPackNameLength));
    pack_row->addWidget(pack_name_edit, phone ? 0 : 1);
    root->addLayout(pack_row);

    status_label = new QLabel(tr("Ready."), this);
    status_label->setTextFormat(Qt::PlainText);
    status_label->setWordWrap(true);
    root->addWidget(status_label);

    auto* footer = new QHBoxLayout;
    footer->setSpacing(bp ? metrics.Px(12, 8, 8) : 6);
    if (!phone) {
        footer->addStretch();
    }
    install_button = new QPushButton(tr("Install Selected"), this);
    install_button->setEnabled(false);
    connect(install_button, &QPushButton::clicked, this, &CheatBrowserDialog::InstallSelected);
    footer->addWidget(install_button);

    close_button = new QPushButton(tr("Close"), this);
    connect(close_button, &QPushButton::clicked, this, &QDialog::accept);
    footer->addWidget(close_button);
    root->addLayout(footer);

    for (QPushButton* button : {fetch_button, reset_url_button, import_json_button,
                                select_all_button, select_none_button, install_button,
                                close_button}) {
        button->setAutoDefault(false);
        button->setDefault(false);
    }

    if (bp) {
        const int text_px = metrics.Px(20, 14, 14);
        const int field_h = metrics.Px(54, 38, 42);
        const int button_h = metrics.Px(54, 38, 42);
        const int button_pad = metrics.Px(22, 14, 12);
        const QFont ui_font = Spotlight::Font(text_px, 500);
        const QFont button_font = Spotlight::Font(text_px, 600);

        for (QLabel* label : {title_summary_label, source_label, build_label, match_status_label,
                              pack_label, status_label}) {
            label->setFont(ui_font);
        }

        const QString field_style =
            QStringLiteral("QLineEdit, QComboBox { font-size: %1px; min-height: %2px; "
                           "max-height: %2px; }")
                .arg(text_px)
                .arg(field_h - 2);
        for (QWidget* field :
             {static_cast<QWidget*>(source_url_edit), static_cast<QWidget*>(build_selector),
              static_cast<QWidget*>(search_edit), static_cast<QWidget*>(pack_name_edit)}) {
            field->setFixedHeight(field_h);
            field->setFont(ui_font);
            field->setStyleSheet(field_style);
        }

        const QString button_style =
            QStringLiteral("QPushButton { font-size: %1px; border-radius: %2px; "
                           "min-height: %3px; max-height: %3px; padding: 0 %4px; }")
                .arg(text_px)
                .arg(button_h / 2)
                .arg(button_h - 2)
                .arg(button_pad);
        for (QPushButton* button : {fetch_button, reset_url_button, import_json_button,
                                    select_all_button, select_none_button, install_button,
                                    close_button}) {
            button->setFixedHeight(button_h);
            button->setFont(button_font);
            button->setFocusPolicy(Qt::StrongFocus);
            button->setStyleSheet(button_style);
        }

        cheat_list->setFont(ui_font);
        cheat_list->setSpacing(metrics.Px(4, 2, 2));

        QFont fixed_font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        fixed_font.setPixelSize(metrics.Px(18, 13, 12));
        code_preview->setFont(fixed_font);
        code_preview->setFocusPolicy(Qt::NoFocus);
    }
}

void CheatBrowserDialog::CancelActiveFetch() {
    timeout_timer->stop();
    response_too_large = false;
    timed_out = false;
    blocked_redirect_target.clear();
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

    const QUrl url(QString::fromStdString(*url_str), QUrl::StrictMode);
    if (!url.isValid()) {
        SetStatus(tr("Malformed database URL."), true);
        return;
    }

    response_buffer.clear();
    response_too_large = false;
    timed_out = false;
    blocked_redirect_target.clear();
    fetch_button->setEnabled(false);
    SetStatus(tr("Fetching %1…").arg(url.toString()));

    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Lichii-CheatBrowser/1.0"));
    request.setRawHeader("Accept-Encoding", "identity");
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::UserVerifiedRedirectPolicy);
    request.setMaximumRedirectsAllowed(5);

    QNetworkReply* reply = network->get(request);
    reply->setReadBufferSize(64 * 1024);
    active_reply = reply;
    timeout_timer->start(kFetchTimeoutMs);

    connect(reply, &QNetworkReply::redirected, this, [this, reply](const QUrl& target_url) {
        if (reply != active_reply) {
            return;
        }
        const QByteArray raw_location = reply->rawHeader("Location");
        QUrl candidate = target_url;
        if (!raw_location.isEmpty()) {
            candidate = QUrl(QString::fromUtf8(raw_location), QUrl::StrictMode);
        }
        const QUrl resolved =
            candidate.isValid()
                ? QUrl(reply->url().resolved(candidate).toString(QUrl::FullyEncoded),
                       QUrl::StrictMode)
                : QUrl{};
        if (resolved.isValid() &&
            FrontendCommon::CheatDb::IsAllowedCatalogRedirectUrl(
                reply->url().toString(QUrl::FullyEncoded).toStdString(),
                resolved.toString(QUrl::FullyEncoded).toStdString())) {
            emit reply->redirectAllowed();
        } else {
            blocked_redirect_target =
                resolved.isValid() ? resolved.toString() : QString::fromUtf8(raw_location);
            if (blocked_redirect_target.isEmpty()) {
                blocked_redirect_target = target_url.toString();
            }
            reply->abort();
        }
    });

    connect(reply, &QNetworkReply::readyRead, this, [this, reply] {
        if (reply != active_reply) {
            return;
        }
        DrainActiveReply(reply);
    });

    connect(reply, &QNetworkReply::finished, this, [this, reply] {
        if (reply != active_reply) {
            reply->deleteLater();
            return;
        }
        if (!response_too_large && !timed_out && blocked_redirect_target.isEmpty() &&
            reply->error() == QNetworkReply::NoError && reply->bytesAvailable() > 0) {
            if (!DrainActiveReply(reply) && active_reply == nullptr) {
                return;
            }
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
        if (timed_out) {
            SetStatus(tr("Request timed out while fetching cheat database."), true);
            return;
        }
        if (!blocked_redirect_target.isEmpty()) {
            SetStatus(tr("Blocked redirect to disallowed URL: %1").arg(blocked_redirect_target),
                      true);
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

bool CheatBrowserDialog::DrainActiveReply(QNetworkReply* reply) {
    while (reply == active_reply && reply->bytesAvailable() > 0) {
        const auto current_size = static_cast<std::size_t>(response_buffer.size());
        if (current_size > FrontendCommon::CheatDb::kMaxCatalogBytes) {
            response_too_large = true;
            reply->abort();
            return false;
        }
        const qint64 max_read =
            static_cast<qint64>(FrontendCommon::CheatDb::kMaxCatalogBytes - current_size) + 1;
        const QByteArray chunk = reply->read(max_read);
        if (chunk.isEmpty()) {
            break;
        }
        response_buffer.append(chunk);
        if (static_cast<std::size_t>(response_buffer.size()) >
            FrontendCommon::CheatDb::kMaxCatalogBytes) {
            response_too_large = true;
            reply->abort();
            return false;
        }
    }
    return !response_too_large;
}

void CheatBrowserDialog::ImportLocalJson() {
    const QString path = QtCommon::Frontend::GetOpenFileName(
        tr("Import Cheat Database JSON"),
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
    const QByteArray bytes =
        file.read(static_cast<qint64>(FrontendCommon::CheatDb::kMaxCatalogBytes) + 1);
    if (file.error() != QFileDevice::NoError) {
        SetStatus(tr("Failed reading %1: %2").arg(path, file.errorString()), true);
        return;
    }
    if (static_cast<std::size_t>(bytes.size()) > FrontendCommon::CheatDb::kMaxCatalogBytes) {
        SetStatus(tr("Selected JSON file exceeds the 4 MiB safety limit."), true);
        return;
    }
    const std::string_view payload(bytes.constData(), static_cast<std::size_t>(bytes.size()));
    ApplyParsedCatalog(
        FrontendCommon::CheatDb::ParseTitleCatalogJson(payload, title_id_hex.toStdString()),
        QFileInfo(path).fileName(), true);
}

void CheatBrowserDialog::ApplyParsedCatalog(FrontendCommon::CheatDb::ParseResult parsed,
                                            const QString& source_label,
                                            bool cancel_active_fetch) {
    if (!parsed.ok) {
        SetStatus(QString::fromStdString(parsed.error), true);
        return;
    }

    if (cancel_active_fetch) {
        CancelActiveFetch();
        fetch_button->setEnabled(true);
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
    if (Spotlight::IsBigPictureActive() && cheat_list->count() > 0 &&
        qobject_cast<QLineEdit*>(focusWidget()) == nullptr) {
        cheat_list->setFocus();
    }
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
    } else if (!catalog.builds.empty()) {
        build_selector->setCurrentIndex(0);
    }

    UpdateBuildMatchLabel();
    ResetBuildSelection();
    PopulateCheatList();
}

void CheatBrowserDialog::UpdateBuildMatchLabel() {
    const int build_idx = build_selector->currentIndex();
    if (catalog.builds.empty() || build_idx < 0 ||
        static_cast<std::size_t>(build_idx) >= catalog.builds.size()) {
        match_status_label->setText(tr("No builds loaded."));
        return;
    }

    const auto& selected_build = catalog.builds[static_cast<std::size_t>(build_idx)];
    if (detected_build_id && *detected_build_id == selected_build.build_id) {
        match_status_label->setText(
            tr("<span style='color:#2e9d5b;'>Exact match for your game's Build ID.</span>"));
    } else if (detected_build_id) {
        match_status_label->setText(
            tr("<span style='color:#c77d19;'>Selected build %1 differs from your game's Build ID "
               "%2 (cheats may not work on your version).</span>")
                .arg(QString::fromStdString(selected_build.build_id),
                     QString::fromStdString(*detected_build_id)));
    } else {
        match_status_label->setText(
            tr("Build ID could not be detected automatically; choose your game's Build ID."));
    }
}

void CheatBrowserDialog::ResetBuildSelection() {
    checked_states.clear();
    const int build_idx = build_selector->currentIndex();
    if (build_idx < 0 || static_cast<std::size_t>(build_idx) >= catalog.builds.size()) {
        return;
    }
    const auto& build = catalog.builds[static_cast<std::size_t>(build_idx)];
    checked_states.resize(build.cheats.size(), false);
    // Preselect only when a single master code exists so conflicting masters are never auto-checked.
    std::size_t master_count = 0;
    std::size_t first_master = 0;
    for (std::size_t i = 0; i < build.cheats.size(); ++i) {
        if (build.cheats[i].is_master) {
            if (master_count == 0) {
                first_master = i;
            }
            ++master_count;
        }
    }
    if (master_count == 1) {
        checked_states[first_master] = true;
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
    const int build_idx = build_selector->currentIndex();
    const auto* build = (build_idx >= 0 && static_cast<std::size_t>(build_idx) < catalog.builds.size())
                            ? &catalog.builds[static_cast<std::size_t>(build_idx)]
                            : nullptr;

    bool master_already_checked = false;
    if (checked && build != nullptr) {
        for (std::size_t i = 0; i < build->cheats.size() && i < checked_states.size(); ++i) {
            if (build->cheats[i].is_master && checked_states[i]) {
                master_already_checked = true;
                break;
            }
        }
    }

    for (int i = 0; i < cheat_list->count(); ++i) {
        QListWidgetItem* item = cheat_list->item(i);
        const auto idx = static_cast<std::size_t>(item->data(kCheatIndexRole).toULongLong());
        if (idx >= checked_states.size()) {
            continue;
        }
        bool next_state = checked;
        if (checked && build != nullptr && idx < build->cheats.size() &&
            build->cheats[idx].is_master) {
            if (master_already_checked && !checked_states[idx]) {
                next_state = false;
            } else {
                master_already_checked = true;
            }
        }
        item->setCheckState(next_state ? Qt::Checked : Qt::Unchecked);
        checked_states[idx] = next_state;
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

    // Copy Build ID and pack name before opening any modal prompt so a concurrent catalog
    // refresh completing during the nested event loop cannot dangle `build`.
    const auto& build = catalog.builds[static_cast<std::size_t>(build_idx)];
    const std::string target_build_id = build.build_id;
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
    const std::string pack_name = pack_name_edit->text().toStdString();
    if (const auto existing = FrontendCommon::CheatDb::FindExistingCheatFilePath(
            load_dir, title_id_hex.toStdString(), target_build_id, pack_name)) {
        const QString existing_path =
            QString::fromStdString(Common::FS::PathToUTF8String(*existing));
        const auto reply = QMessageBox::question(
            this, tr("Replace Existing Cheat File?"),
            tr("A cheat file already exists at:\n%1\n\nReplacing it will remove any "
               "unselected cheats currently stored in that file. Continue?")
                .arg(existing_path),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (reply != QMessageBox::Yes) {
            return;
        }
    }

    const auto install = FrontendCommon::CheatDb::InstallSelectedCheats(
        load_dir, title_id_hex.toStdString(), target_build_id, pack_name, selected,
        pending_disabled_addons, parent_title_id);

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
