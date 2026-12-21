// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "lichii/multiplayer/chat_room.h"
#include "lichii/spotlight/dialog.h"

class QShowEvent;

namespace Ui {
class ClientRoom;
}

namespace Multiplayer {
class RoomForm;
}

class ClientRoomWindow : public Spotlight::Dialog {
    Q_OBJECT

public:
    explicit ClientRoomWindow(QWidget* parent);
    ~ClientRoomWindow();

    void RetranslateUi();
    void UpdateIconDisplay();
    void PrepareForShow();
    void InvalidateModCache();

public slots:
    void OnRoomUpdate(const Network::RoomInformation&);
    void OnStateChange(const Network::RoomMember::State&);

signals:
    void RoomInformationChanged(const Network::RoomInformation&);
    void StateChanged(const Network::RoomMember::State&);
    void ShowNotification();

protected:
    void showEvent(QShowEvent* event) override;

private:
    void Disconnect();
    void UpdateView();
    void SetModPerms(bool is_mod);
    const std::vector<std::string>& GetCachedLocalMods(u64 game_id);

    QStandardItemModel* player_list;
    std::unique_ptr<Ui::ClientRoom> ui;
    std::unique_ptr<Multiplayer::RoomForm> room_form;
    std::optional<u64> cached_mod_game_id;
    std::vector<std::string> cached_local_mods;
};
