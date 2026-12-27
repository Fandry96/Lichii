// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <future>
#include <QColor>
#include <QImage>
#include <QList>
#include <QLocale>
#include <QMetaType>
#include <QShowEvent>
#include <QStringList>
#include <QTime>
#include <QtConcurrentRun>
#include "common/logging.h"
#include "common/room_mod_manifest.h"
#include "lichii/multiplayer/client_room.h"
#include "lichii/multiplayer/message.h"
#include "lichii/multiplayer/mod_manifest.h"
#include "lichii/multiplayer/moderation_dialog.h"
#include "lichii/multiplayer/room_layout.h"
#include "lichii/multiplayer/state.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "network/announce_multiplayer_session.h"
#include "qt_common/game_list/game_list_p.h"
#include "ui_client_room.h"

ClientRoomWindow::ClientRoomWindow(QWidget* parent)
    : Spotlight::Dialog(parent), ui(std::make_unique<Ui::ClientRoom>()) {
    ui->setupUi(this);
    SetIcon(u"chat-circle", Spotlight::Color::Success());
    resize(868, 490);
    ui->description->setFont(Spotlight::Font(14, 400));
    Spotlight::SetTextColor(ui->description, QColor(0xff, 0xff, 0xff, 0xb8));
    ui->moderation->setIcon(Spotlight::Icon(u"shield", Spotlight::Color::Text(), 16));
    ui->disconnect->setProperty("kind", QStringLiteral("destructive"));
    ui->disconnect->setIcon(Spotlight::Icon(u"sign-out", Spotlight::Color::AccentLight(), 16));
    for (auto* button : {ui->moderation, ui->disconnect}) {
        button->setMinimumHeight(40);
    }
    ui->chat->Initialize();

    // setup the callbacks for network updates
    if (auto member = Network::GetRoomMember().lock()) {
        member->BindOnRoomInformationChanged(
            [this](const Network::RoomInformation& info) { emit RoomInformationChanged(info); });
        member->BindOnStateChanged(
            [this](const Network::RoomMember::State& state) { emit StateChanged(state); });

        connect(this, &ClientRoomWindow::RoomInformationChanged, this,
                &ClientRoomWindow::OnRoomUpdate);
        connect(this, &ClientRoomWindow::StateChanged, this, &::ClientRoomWindow::OnStateChange);
        // Update the state
        OnStateChange(member->GetState());
    } else {
        // TODO (jroweboy) network was not initialized?
    }

    connect(ui->disconnect, &QPushButton::clicked, this, &ClientRoomWindow::Disconnect);
    ui->disconnect->setDefault(false);
    ui->disconnect->setAutoDefault(false);
    connect(ui->moderation, &QPushButton::clicked, [this] {
        ModerationDialog dialog(this);
        dialog.exec();
    });
    ui->moderation->setDefault(false);
    ui->moderation->setAutoDefault(false);
    connect(ui->chat, &ChatRoom::UserPinged, this, &ClientRoomWindow::ShowNotification);
    UpdateView();
}

ClientRoomWindow::~ClientRoomWindow() = default;

void ClientRoomWindow::PrepareForShow() {
    const bool moderator = !ui->moderation->isHidden();
    if (room_form) {
        room_form.reset();
        ui->moderation->setVisible(moderator);
        ui->chat->setMinimumHeight(0);
        SetIcon(u"chat-circle", Spotlight::Color::Success());
    }
    ui->chat->PrepareForShow(parentWidget()->window()->size());
    if (!Spotlight::IsBigPictureActive()) {
        return;
    }
    const Multiplayer::RoomMetrics metrics(parentWidget()->window()->size());
    SetIcon(u"users", Spotlight::Color::Accent());
    room_form = std::make_unique<Multiplayer::RoomForm>(this, metrics, 1500, 1000);
    ui->chat->setMinimumHeight(metrics.Pixels(365, 245, 450));
    room_form->grid->addWidget(room_form->Take(ui->description), 0, 0, 1, 2);
    room_form->grid->addWidget(room_form->Take(ui->chat), 1, 0, 1, 2);
    room_form->grid->setRowStretch(1, 1);
    room_form->buttons->addWidget(room_form->Take(ui->moderation));
    room_form->buttons->addWidget(room_form->Take(ui->disconnect));
    ui->moderation->setVisible(moderator);
    room_form->Finish(metrics);
}

void ClientRoomWindow::SetModPerms(bool is_mod) {
    ui->chat->SetModPerms(is_mod);
    ui->moderation->setVisible(is_mod);
    ui->moderation->setDefault(false);
    ui->moderation->setAutoDefault(false);
}

void ClientRoomWindow::RetranslateUi() {
    ui->retranslateUi(this);
    ui->chat->RetranslateUi();
}

void ClientRoomWindow::OnRoomUpdate(const Network::RoomInformation& info) {
    UpdateView();
}

void ClientRoomWindow::OnStateChange(const Network::RoomMember::State& state) {
    cached_mod_game_id.reset();
    cached_local_mods.clear();
    if (state == Network::RoomMember::State::Joined ||
        state == Network::RoomMember::State::Moderator) {
        ui->chat->Clear();
        ui->chat->AppendStatusMessage(tr("Connected"), true);
        SetModPerms(state == Network::RoomMember::State::Moderator);
    }
    UpdateView();
}

void ClientRoomWindow::showEvent(QShowEvent* event) {
    Spotlight::Dialog::showEvent(event);
    if (!event->spontaneous()) {
        cached_mod_game_id.reset();
        cached_local_mods.clear();
        if (auto member = Network::GetRoomMember().lock(); member && member->IsConnected()) {
            UpdateView();
        }
    }
}

void ClientRoomWindow::InvalidateModCache() {
    cached_mod_game_id.reset();
    cached_local_mods.clear();
    if (isVisible()) {
        if (auto member = Network::GetRoomMember().lock(); member && member->IsConnected()) {
            UpdateView();
        }
    }
}

const std::vector<std::string>& ClientRoomWindow::GetCachedLocalMods(u64 game_id) {
    if (!cached_mod_game_id.has_value() || *cached_mod_game_id != game_id) {
        const auto* mp_state = qobject_cast<MultiplayerState*>(parentWidget());
        cached_local_mods = MultiplayerModManifest::CollectLocalGameMods(
            mp_state ? &mp_state->GetSystem() : nullptr, game_id);
        cached_mod_game_id = game_id;
    }
    return cached_local_mods;
}

void ClientRoomWindow::Disconnect() {
    auto parent = static_cast<MultiplayerState*>(parentWidget());
    if (parent->OnCloseRoom()) {
        ui->chat->AppendStatusMessage(tr("Disconnected"));
        close();
    }
}

void ClientRoomWindow::UpdateView() {
    if (auto member = Network::GetRoomMember().lock()) {
        if (member->IsConnected()) {
            ui->chat->Enable();
            ui->disconnect->setEnabled(true);
            auto memberlist = member->GetMemberInformationSnapshot();
            ui->chat->SetPlayerList(memberlist);
            const auto information = member->GetRoomInformation();
            setWindowTitle(
                tr("%1 · %2").arg(QString::fromStdString(information.name),
                                  QString::fromStdString(information.preferred_game.name)));
            QString subtitle = tr("%1/%2 members · connected")
                                   .arg(memberlist.size())
                                   .arg(information.member_slots);
            QString mod_tooltip;
            if (information.has_mod_manifest || !information.mod_list.empty() ||
                information.mod_list_truncated) {
                const auto& local_mods = GetCachedLocalMods(information.preferred_game.id);
                const auto diff = Common::RoomModManifest::CompareMods(
                    information.mod_list, local_mods, information.mod_list_truncated, false,
                    information.has_mod_manifest);
                const QString room_mods_label =
                    information.mod_list.empty()
                        ? tr("None (vanilla)")
                        : MultiplayerModManifest::JoinModNames(information.mod_list);

                switch (diff.status) {
                case Common::RoomModManifest::CompatibilityStatus::NoModsAdvertised:
                    break;
                case Common::RoomModManifest::CompatibilityStatus::Compatible:
                    subtitle += tr(" · Mods match (%1)").arg(diff.matched.size());
                    mod_tooltip = tr("Active room mods: %1").arg(room_mods_label);
                    break;
                case Common::RoomModManifest::CompatibilityStatus::Incomplete:
                    subtitle += tr(" · Mods incomplete (>%1 mods)")
                                    .arg(Common::RoomModManifest::kMaxRoomMods);
                    mod_tooltip =
                        tr("Room mods (%1%2): %3\nManifest truncated at %4 mods — cannot verify "
                           "full compatibility.")
                            .arg(information.mod_list.size())
                            .arg(information.mod_list_truncated ? QStringLiteral("+") : QString())
                            .arg(room_mods_label)
                            .arg(Common::RoomModManifest::kMaxRoomMods);
                    break;
                case Common::RoomModManifest::CompatibilityStatus::Mismatch: {
                    subtitle += tr(" · Mod mismatch (%1 missing, %2 extra)")
                                    .arg(diff.missing.size())
                                    .arg(diff.extra.size());
                    QStringList details;
                    details << tr("Room mods (%1%2): %3")
                                   .arg(information.mod_list.size())
                                   .arg(information.mod_list_truncated ? QStringLiteral("+")
                                                                       : QString())
                                   .arg(room_mods_label);
                    if (!diff.missing.empty()) {
                        details << tr("Missing locally: %1")
                                       .arg(MultiplayerModManifest::JoinModNames(diff.missing));
                    }
                    if (!diff.extra.empty()) {
                        details << tr("Extra local mods: %1")
                                       .arg(MultiplayerModManifest::JoinModNames(diff.extra));
                    }
                    if (diff.truncated) {
                        details << tr("Note: mod list was truncated at %1 mods.")
                                       .arg(Common::RoomModManifest::kMaxRoomMods);
                    }
                    mod_tooltip = details.join(QLatin1Char('\n'));
                    break;
                }
                }
            }
            SetSubtitle(subtitle);
            ui->description->setText(QString::fromStdString(information.description));
            ui->description->setToolTip(mod_tooltip);
            return;
        }
    }
    // TODO(B3N30): can't get RoomMember*, show error and close window
    close();
}

void ClientRoomWindow::UpdateIconDisplay() {
    ui->chat->UpdateIconDisplay();
}
