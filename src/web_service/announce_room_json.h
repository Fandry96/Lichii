// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <thread>
#include <vector>
#include <functional>
#include <string>
#include "common/announce_multiplayer_room.h"
#include "web_service/web_backend.h"

namespace WebService {

/**
 * Parses a /lobby reply into a room list. A reply that is not the expected JSON (a proxy or
 * error page, a truncated body) logs and yields an empty list instead of throwing.
 */
AnnounceMultiplayerRoom::RoomList ParseRoomListReply(const std::string& reply);

/**
 * Implementation of AnnounceMultiplayerRoom::Backend that (de)serializes room information into/from
 * JSON, and submits/gets it to/from the Lichii web service
 */
class RoomJson : public AnnounceMultiplayerRoom::Backend {
public:
    RoomJson(const std::string& host_, const std::string& username_, const std::string& token_)
        : host{host_}, username{username_}, token{token_}, client(host_, username_, token_) {}
    ~RoomJson() = default;
    void SetRoomInformation(const std::string& name, const std::string& description, const u16 port,
                            const u32 max_player, const u32 net_version, const bool has_password,
                            const AnnounceMultiplayerRoom::GameInfo& preferred_game,
                            const std::vector<std::string>& mod_list = {},
                            bool mod_list_truncated = false,
                            bool has_mod_manifest = false) override;
    void AddPlayer(const AnnounceMultiplayerRoom::Member& member) override;
    WebResult Update() override;
    WebResult Register() override;
    void ClearPlayers() override;
    AnnounceMultiplayerRoom::RoomList GetRoomList() override;
    void Delete() override;

private:
    AnnounceMultiplayerRoom::Room room;
    const std::string host;
    const std::string username;
    const std::string token;
    Client client; ///< Only for Register and Update, which never run at the same time
    std::string room_id;
    std::vector<std::jthread> detached_tasks; ///< Last: they use the members above
};

} // namespace WebService
