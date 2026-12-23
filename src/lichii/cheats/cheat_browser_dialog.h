// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <QDialog>
#include <QPointer>
#include <QString>

#include "common/common_types.h"
#include "frontend_common/cheat_db.h"

class QComboBox;
class QEvent;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QNetworkAccessManager;
class QNetworkReply;
class QPlainTextEdit;
class QPushButton;
class QTimer;

class CheatBrowserDialog final : public QDialog {
    Q_OBJECT

public:
    explicit CheatBrowserDialog(u64 title_id_, QString detected_build_id_,
                                std::vector<std::string> disabled_addons_ = {},
                                u64 parent_title_id_ = 0, QWidget* parent = nullptr);
    ~CheatBrowserDialog() override;

    [[nodiscard]] bool InstalledCheats() const noexcept {
        return installed_any;
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void BuildUi();
    void FetchCatalog();
    bool DrainActiveReply(QNetworkReply* reply);
    void CancelActiveFetch();
    void ImportLocalJson();
    void ApplyParsedCatalog(FrontendCommon::CheatDb::ParseResult parsed,
                            const QString& source_label, bool cancel_active_fetch = false);
    void PopulateBuildSelector();
    void UpdateBuildMatchLabel();
    void ResetBuildSelection();
    void PopulateCheatList();
    void UpdateCheatPreview();
    void UpdateInstallState();
    void SetAllVisibleChecked(bool checked);
    void InstallSelected();
    void SetStatus(const QString& text, bool is_error = false);

    const QString title_id_hex;
    const u64 parent_title_id;
    const std::optional<std::string> detected_build_id;
    const std::vector<std::string> pending_disabled_addons;

    QNetworkAccessManager* network{nullptr};
    QPointer<QNetworkReply> active_reply;
    QTimer* timeout_timer{nullptr};
    QByteArray response_buffer;
    bool response_too_large{false};
    bool timed_out{false};
    QString blocked_redirect_target;

    FrontendCommon::CheatDb::TitleCheatCatalog catalog;
    std::vector<bool> checked_states;
    bool installed_any{false};

    QLabel* title_summary_label{nullptr};
    QLineEdit* source_url_edit{nullptr};
    QPushButton* fetch_button{nullptr};
    QPushButton* reset_url_button{nullptr};
    QPushButton* import_json_button{nullptr};
    QComboBox* build_selector{nullptr};
    QLabel* match_status_label{nullptr};
    QLineEdit* search_edit{nullptr};
    QListWidget* cheat_list{nullptr};
    QPlainTextEdit* code_preview{nullptr};
    QLineEdit* pack_name_edit{nullptr};
    QLabel* status_label{nullptr};
    QPushButton* select_all_button{nullptr};
    QPushButton* select_none_button{nullptr};
    QPushButton* install_button{nullptr};
    QPushButton* close_button{nullptr};
};
